#include "sync/sync_lab.hpp"

#include <algorithm>
#include <atomic>
#include <barrier>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <semaphore>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "algo/deadlock.hpp"
#include "util/sys.hpp"

namespace nexus {

namespace {

int number(const Json& request, const char* key, int fallback, int min, int max) {
  int64_t n = request[key].integer(fallback);
  if (n < min || n > max)
    throw std::invalid_argument(std::string(key) + " must be from " + std::to_string(min) + " to " + std::to_string(max));
  return static_cast<int>(n);
}

void sleep_us(int64_t us) { std::this_thread::sleep_for(std::chrono::microseconds(us)); }

// Runs `body(i)` on `count` threads that all start at the same moment.
template <typename Body>
void run_together(int count, Body body) {
  std::barrier start(count);
  std::vector<std::jthread> threads;  // joined when this goes out of scope
  for (int i = 0; i < count; ++i)
    threads.emplace_back([&, i] {
      start.arrive_and_wait();
      body(i);
    });
}

// A coloured bar in a thread's row of the timeline.
struct Span {
  int thread;
  const char* what;
  int64_t start;
  int64_t end;
};

// Each thread records into its own list, so that measuring adds no synchronization to
// the very thing being measured.
class Timeline {
 public:
  explicit Timeline(int threads) : spans_(static_cast<size_t>(threads)), origin_(monotonic_us()) {}
  int64_t now() const { return monotonic_us() - origin_; }
  void add(int thread, const char* what, int64_t start, int64_t end) {
    spans_[static_cast<size_t>(thread)].push_back({thread, what, start, end});
  }
  int64_t total(int first_thread, int last_thread, std::string_view what) const {
    int64_t sum = 0;
    for (int t = first_thread; t < last_thread; ++t)
      for (auto& s : spans_[static_cast<size_t>(t)]) sum += s.what == what ? s.end - s.start : 0;
    return sum;
  }
  Json json() const {
    Json out = Json::array();
    for (auto& list : spans_)
      for (auto& s : list)
        out.push(Json::object({{"thread", s.thread}, {"what", s.what}, {"start", static_cast<double>(s.start) / 1000},
                               {"end", static_cast<double>(s.end) / 1000}}));
    return out;
  }

 private:
  std::vector<std::vector<Span>> spans_;
  int64_t origin_;
};

}  // namespace

// -------------------------------------------------------------- race condition

Json race_demo(const Json& r) {
  const int threads = number(r, "threads", 4, 1, 16);
  const int per_thread = number(r, "increments", 100'000, 1, 1'000'000);
  const int64_t expected = static_cast<int64_t>(threads) * per_thread;
  Json results = Json::array();

  auto measure = [&](const char* name, auto increment, auto read) {
    int64_t start = monotonic_us();
    run_together(threads, [&](int id) {
      for (int i = 1; i <= per_thread; ++i) increment(id, i);
    });
    int64_t elapsed = monotonic_us() - start;
    int64_t actual = read();
    results.push(Json::object({{"method", name}, {"expected", expected}, {"actual", actual}, {"lost", expected - actual},
                               {"ms", static_cast<double>(elapsed) / 1000}}));
  };

  {
    // "counter++" is three steps: read, add, write. Two threads that read the same
    // value both write back the same result, and one increment is lost. The separate
    // atomic load and store make exactly that visible, without the undefined behaviour
    // that a plain shared int would have in C++.
    std::atomic<int64_t> counter{0};
    measure("none", [&](int id, int i) {
      int64_t value = counter.load(std::memory_order_relaxed);
      // An unlucky interruption between reading and writing. With several CPUs the
      // problem shows up without this, on a single CPU it would be rare.
      if (i % (1009 + 61 * id) == 0) std::this_thread::yield();
      counter.store(value + 1, std::memory_order_relaxed);
    }, [&] { return counter.load(); });
  }
  {
    int64_t counter = 0;
    std::mutex mutex;
    measure("mutex", [&](int, int) {
      std::lock_guard lock(mutex);
      ++counter;
    }, [&] { return counter; });
  }
  {
    int64_t counter = 0;
    std::binary_semaphore semaphore(1);
    measure("semaphore", [&](int, int) {
      semaphore.acquire();
      ++counter;
      semaphore.release();
    }, [&] { return counter; });
  }
  {
    std::atomic<int64_t> counter{0};
    measure("atomic", [&](int, int) { counter.fetch_add(1, std::memory_order_relaxed); }, [&] { return counter.load(); });
  }
  return Json::object({{"results", results}});
}

// ----------------------------------------------------------- producer-consumer

Json producer_consumer_demo(const Json& r) {
  const int producers = number(r, "producers", 2, 1, 8);
  const int consumers = number(r, "consumers", 2, 1, 8);
  const int capacity = number(r, "capacity", 4, 1, 32);
  const int items = number(r, "items", 24, 1, 200);
  const int produce_ms = number(r, "produce_ms", 8, 0, 50);
  const int consume_ms = number(r, "consume_ms", 12, 0, 50);

  std::counting_semaphore<64> empty_slots(capacity);  // producers wait here when full
  std::counting_semaphore<256> full_slots(0);         // consumers wait here when empty
  std::mutex mutex;                                   // protects the buffer itself
  std::vector<int> buffer;
  std::atomic<int> to_produce{items}, to_consume{items};
  std::vector<std::pair<int64_t, int>> fill{{0, 0}};  // buffer level over time, under `mutex`
  std::vector<int> consumed;                          // under `mutex`
  Timeline timeline(producers + consumers);

  run_together(producers + consumers, [&](int id) {
    if (id < producers) {
      for (int item; (item = to_produce.fetch_sub(1)) > 0;) {
        int64_t t0 = timeline.now();
        sleep_us(produce_ms * 1000);
        int64_t t1 = timeline.now();
        // The order matters: taking the mutex before waiting for a slot would block
        // the consumers that have to make the slot free. That is a deadlock.
        empty_slots.acquire();
        int64_t t2 = timeline.now();
        {
          std::lock_guard lock(mutex);
          buffer.push_back(item);
          fill.emplace_back(timeline.now(), static_cast<int>(buffer.size()));
        }
        full_slots.release();
        timeline.add(id, "work", t0, t1);
        timeline.add(id, "wait", t1, t2);
      }
    } else {
      while (to_consume.fetch_sub(1) > 0) {
        int64_t t0 = timeline.now();
        full_slots.acquire();
        int64_t t1 = timeline.now();
        {
          std::lock_guard lock(mutex);
          consumed.push_back(buffer.front());
          buffer.erase(buffer.begin());
          fill.emplace_back(timeline.now(), static_cast<int>(buffer.size()));
        }
        empty_slots.release();
        sleep_us(consume_ms * 1000);
        timeline.add(id, "wait", t0, t1);
        timeline.add(id, "work", t1, timeline.now());
      }
    }
  });

  std::sort(consumed.begin(), consumed.end());
  bool each_once = static_cast<int>(consumed.size()) == items &&
                   std::adjacent_find(consumed.begin(), consumed.end()) == consumed.end();
  int peak = 0;
  Json levels = Json::array();
  for (auto [t, n] : fill) {
    peak = std::max(peak, n);
    levels.push(Json::object({{"time", static_cast<double>(t) / 1000}, {"level", n}}));
  }
  return Json::object({{"producers", producers}, {"consumers", consumers}, {"capacity", capacity}, {"spans", timeline.json()},
                       {"levels", levels}, {"peak", peak}, {"consumed", consumed.size()}, {"correct", each_once && peak <= capacity},
                       {"producer_wait_ms", static_cast<double>(timeline.total(0, producers, "wait")) / 1000},
                       {"consumer_wait_ms", static_cast<double>(timeline.total(producers, producers + consumers, "wait")) / 1000},
                       {"total_ms", static_cast<double>(timeline.now()) / 1000}});
}

// ------------------------------------------------------------- readers-writers

namespace {

class ReadWriteLock {
 public:
  explicit ReadWriteLock(bool writers_first) : writers_first_(writers_first) {}

  void lock_read() {
    std::unique_lock lock(mutex_);
    // Favouring readers is faster but can starve writers: as long as readers keep
    // overlapping, readers_ never drops to zero. Favouring writers makes new readers
    // queue up behind a waiting writer.
    changed_.wait(lock, [&] { return !writing_ && !(writers_first_ && writers_waiting_ > 0); });
    ++readers_;
  }
  void unlock_read() {
    std::lock_guard lock(mutex_);
    if (--readers_ == 0) changed_.notify_all();
  }
  void lock_write() {
    std::unique_lock lock(mutex_);
    ++writers_waiting_;
    changed_.wait(lock, [&] { return !writing_ && readers_ == 0; });
    --writers_waiting_;
    writing_ = true;
  }
  void unlock_write() {
    std::lock_guard lock(mutex_);
    writing_ = false;
    changed_.notify_all();
  }

 private:
  const bool writers_first_;
  std::mutex mutex_;
  std::condition_variable changed_;
  int readers_ = 0;
  int writers_waiting_ = 0;
  bool writing_ = false;
};

}  // namespace

Json readers_writers_demo(const Json& r) {
  const int readers = number(r, "readers", 5, 1, 12);
  const int writers = number(r, "writers", 2, 1, 6);
  const int rounds = number(r, "rounds", 5, 1, 20);
  const int read_ms = number(r, "read_ms", 14, 1, 50);
  const int write_ms = number(r, "write_ms", 10, 1, 50);
  const std::string favour = r["favour"].str("readers");
  if (favour != "readers" && favour != "writers") throw std::invalid_argument("favour must be readers or writers");

  ReadWriteLock lock(favour == "writers");
  std::atomic<int> reading{0}, writing{0}, peak{0}, violations{0};
  Timeline timeline(readers + writers);

  run_together(readers + writers, [&](int id) {
    bool reader = id < readers;
    sleep_us(reader ? id * 3000 : 5000);  // staggered, so that the readers overlap
    for (int round = 0; round < rounds; ++round) {
      int64_t t0 = timeline.now();
      if (reader) lock.lock_read();
      else lock.lock_write();
      int64_t t1 = timeline.now();
      if (reader) {
        int now = ++reading;
        for (int seen = peak; now > seen && !peak.compare_exchange_weak(seen, now);) {}
        if (writing != 0) ++violations;
        sleep_us(read_ms * 1000);
        --reading;
      } else {
        if (++writing != 1 || reading != 0) ++violations;
        sleep_us(write_ms * 1000);
        --writing;
      }
      int64_t t2 = timeline.now();
      if (reader) lock.unlock_read();
      else lock.unlock_write();
      timeline.add(id, "wait", t0, t1);
      timeline.add(id, reader ? "read" : "write", t1, t2);
      sleep_us(reader ? 3000 : 6000);
    }
  });

  auto average = [&](int from, int to) {
    return static_cast<double>(timeline.total(from, to, "wait")) / 1000 / ((to - from) * rounds);
  };
  return Json::object({{"readers", readers}, {"writers", writers}, {"favour", favour}, {"spans", timeline.json()},
                       {"peak_readers", peak.load()}, {"violations", violations.load()},
                       {"reader_wait_ms", average(0, readers)}, {"writer_wait_ms", average(readers, readers + writers)},
                       {"total_ms", static_cast<double>(timeline.now()) / 1000}});
}

// --------------------------------------------------------- dining philosophers

namespace {

// The forks, plus a record of who holds and who wants what. Because one mutex guards
// all of it, a snapshot of the graph is always consistent.
class Table {
 public:
  explicit Table(int seats) : holder_(static_cast<size_t>(seats), -1), wants_(static_cast<size_t>(seats), -1) {}

  bool pick_up(int philosopher, int fork) {  // false if the dinner was called off
    std::unique_lock lock(mutex_);
    size_t p = static_cast<size_t>(philosopher), f = static_cast<size_t>(fork);
    wants_[p] = fork;
    changed_.wait(lock, [&] { return cancelled_ || holder_[f] < 0; });
    wants_[p] = -1;
    if (cancelled_) return false;
    holder_[f] = philosopher;
    return true;
  }
  void put_down(int fork) {
    std::lock_guard lock(mutex_);
    holder_[static_cast<size_t>(fork)] = -1;
    changed_.notify_all();
  }
  void cancel() {
    std::lock_guard lock(mutex_);
    cancelled_ = true;
    changed_.notify_all();
  }
  std::vector<Edge> graph() const {
    std::lock_guard lock(mutex_);
    std::vector<Edge> edges;
    for (size_t i = 0; i < holder_.size(); ++i) {
      if (holder_[i] >= 0) edges.push_back({"F" + std::to_string(i + 1), "P" + std::to_string(holder_[i] + 1)});
      if (wants_[i] >= 0) edges.push_back({"P" + std::to_string(i + 1), "F" + std::to_string(wants_[i] + 1)});
    }
    return edges;
  }

 private:
  mutable std::mutex mutex_;
  std::condition_variable changed_;
  std::vector<int> holder_;  // fork -> philosopher
  std::vector<int> wants_;   // philosopher -> fork
  bool cancelled_ = false;
};

}  // namespace

Json philosophers_demo(const Json& r) {
  const int seats = number(r, "philosophers", 5, 2, 9);
  const int rounds = number(r, "rounds", 4, 1, 20);
  const std::string strategy = r["strategy"].str("naive");
  if (strategy != "naive" && strategy != "ordered" && strategy != "waiter")
    throw std::invalid_argument("strategy must be naive, ordered or waiter");

  Table table(seats);
  // The waiter lets only N-1 sit down at once, so at least one can always get both forks.
  std::counting_semaphore<16> waiter(seats - 1);
  // "Naive" can go well thousands of times before the unlucky moment arrives in which
  // everyone holds exactly one fork. This barrier makes sure that it arrives in round 1.
  // What follows is a real deadlock between real threads.
  std::barrier everyone_holds_one(seats);
  std::atomic<int> meals{0};
  std::atomic<bool> over{false};
  Timeline timeline(seats);
  std::vector<std::string> cycle;
  int64_t deadlock_at = -1;

  std::jthread dinner([&] {
    run_together(seats, [&](int id) {
      int left = id, right = (id + 1) % seats;
      // Always taking the lower-numbered fork first makes a circular wait impossible.
      int first = strategy == "ordered" ? std::min(left, right) : left;
      int second = strategy == "ordered" ? std::max(left, right) : right;
      for (int round = 0; round < rounds; ++round) {
        int64_t t0 = timeline.now();
        sleep_us(4000);  // think
        int64_t t1 = timeline.now();
        timeline.add(id, "think", t0, t1);
        if (strategy == "waiter") waiter.acquire();
        bool ok = table.pick_up(id, first);
        if (ok) sleep_us(1000);
        if (strategy == "naive" && round == 0) everyone_holds_one.arrive_and_wait();
        bool both = ok && table.pick_up(id, second);
        int64_t t2 = timeline.now();
        timeline.add(id, "wait", t1, t2);
        if (both) {
          sleep_us(6000);  // eat
          ++meals;
          timeline.add(id, "eat", t2, timeline.now());
          table.put_down(second);
        }
        if (ok) table.put_down(first);
        if (strategy == "waiter") waiter.release();
        if (!both) return;
      }
    });
    over = true;
  });
  // Watch the resource graph while they eat. Every fork is a single instance, so a
  // cycle is proof of a deadlock: no philosopher in it can ever continue.
  while (!over) {
    sleep_us(3000);
    if (deadlock_at >= 0) continue;
    cycle = find_cycle(table.graph());
    if (!cycle.empty()) {
      deadlock_at = timeline.now();
      sleep_us(40'000);  // leave it standing for a moment, so that the timeline shows it
      table.cancel();
    }
  }
  dinner.join();
  return Json::object({{"philosophers", seats}, {"strategy", strategy}, {"spans", timeline.json()}, {"meals", meals.load()},
                       {"expected_meals", seats * rounds}, {"deadlock", deadlock_at >= 0}, {"cycle", Json::strings(cycle)},
                       {"deadlock_ms", static_cast<double>(deadlock_at) / 1000},
                       {"total_ms", static_cast<double>(timeline.now()) / 1000}});
}

}  // namespace nexus
