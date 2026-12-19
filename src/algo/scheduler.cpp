#include "algo/scheduler.hpp"

#include <algorithm>
#include <cmath>
#include <stdexcept>

namespace nexus {

// --------------------------------------------------------------- common part

size_t Policy::best(Us now) const {
  size_t winner = 0;
  for (size_t i = 1; i < ready_.size(); ++i)
    if (rank(*ready_[i], now) < rank(*ready_[winner], now)) winner = i;
  return winner;
}

void Policy::push(Task& task, Why why, Us now) {
  task.ready_since = now;
  on_push(task, why, now);
  ready_.push_back(&task);
}

Task* Policy::pop(Us now) {
  if (ready_.empty()) return nullptr;
  auto it = ready_.begin() + static_cast<std::ptrdiff_t>(best(now));
  Task* task = *it;
  on_pop(*task, now);
  ready_.erase(it);
  task->waiting += now - task->ready_since;
  task->slice_used = 0;
  if (task->first_run < 0) task->first_run = now;
  return task;
}

bool Policy::should_preempt(const Task& running, Us now) const {
  if (!preempts_by_rank() || ready_.empty()) return false;
  return rank(*ready_[best(now)], now) + margin() < rank(running, now);
}

// ------------------------------------------------------------------- policies

namespace {

// First Come First Served: runs each task until it finishes or waits for I/O.
class Fcfs : public Policy {
 protected:
  double rank(const Task&, Us) const override { return 0; }
};

// Round Robin: FCFS with a time limit per turn.
class RoundRobin : public Fcfs {
 public:
  explicit RoundRobin(Us quantum) : quantum_(quantum) {}
  Us slice(const Task& t) const override { return quantum_ - t.slice_used; }

 private:
  Us quantum_;
};

// Shortest Job First. The preemptive version is Shortest Remaining Time First.
class ShortestFirst : public Policy {
 public:
  explicit ShortestFirst(bool preemptive) : preemptive_(preemptive) {}

 protected:
  double rank(const Task& t, Us) const override { return static_cast<double>(t.remaining()); }
  bool preempts_by_rank() const override { return preemptive_; }

 private:
  bool preemptive_;
};

class Priority : public Policy {
 public:
  explicit Priority(const PolicyOptions& o) : preemptive_(o.preemptive), aging_(o.aging) {}

 protected:
  double rank(const Task& t, Us now) const override {
    // A ready task gains one level per aging interval. A running task keeps the bonus
    // it was chosen with; otherwise it would be preempted again at once.
    bool is_ready = std::find(ready_.begin(), ready_.end(), &t) != ready_.end();
    return t.spec.priority - (is_ready ? waiting_bonus(t, now) : t.bonus);
  }
  bool preempts_by_rank() const override { return preemptive_; }
  void on_push(Task& t, Why, Us) override { t.bonus = 0; }
  void on_pop(Task& t, Us now) override { t.bonus = waiting_bonus(t, now); }

 private:
  int waiting_bonus(const Task& t, Us now) const {
    return aging_ ? static_cast<int>((now - t.ready_since) / aging_) : 0;
  }
  bool preemptive_;
  Us aging_;
};

// Multilevel Feedback Queue: new tasks start at the top. Whoever uses up the time
// allowed at a level moves down, where turns are longer but come later. Short,
// interactive tasks therefore stay near the top without anyone having to declare them.
class Mlfq : public Policy {
 public:
  explicit Mlfq(const PolicyOptions& o) : quantum_(o.quantum), boost_(o.boost) {}

  Us slice(const Task& t) const override { return allowance(t.level) - t.level_used; }

  void charge(Task& t, Us used, Us now) override {
    refresh(t, now);
    t.level_used += used;
  }

 protected:
  double rank(const Task& t, Us now) const override { return t.epoch == epoch(now) ? t.level : 0; }
  bool preempts_by_rank() const override { return true; }

  void on_push(Task& t, Why, Us now) override {
    refresh(t, now);
    // Counting time per level, not per turn, stops a task from staying on top by
    // giving up the CPU just before its turn ends.
    if (t.level_used >= allowance(t.level)) {
      t.level = std::min(t.level + 1, kLevels - 1);
      t.level_used = 0;
    }
  }
  void on_pop(Task& t, Us now) override { refresh(t, now); }

 private:
  static constexpr int kLevels = 3;
  Us allowance(int level) const { return quantum_ << level; }  // q, 2q, 4q
  int64_t epoch(Us now) const { return boost_ ? now / boost_ : 0; }
  void refresh(Task& t, Us now) const {  // the periodic boost, applied when next looked at
    if (t.epoch == epoch(now)) return;
    t.epoch = epoch(now);
    t.level = 0;
    t.level_used = 0;
  }
  Us quantum_;
  Us boost_;
};

// Proportional share, the idea behind Linux's CFS: always run the task that has
// received the least CPU time, where time counts less for more important tasks.
class Fair : public Policy {
 public:
  explicit Fair(Us quantum) : granularity_(static_cast<double>(quantum)) {}

  void charge(Task& t, Us used, Us) override { t.vruntime += static_cast<double>(used) * cost(t); }

 protected:
  double rank(const Task& t, Us) const override { return t.vruntime; }
  bool preempts_by_rank() const override { return true; }
  double margin() const override { return granularity_; }  // avoids switching all the time

  void on_push(Task& t, Why why, Us) override {
    // Someone who was away must not be owed all the time they missed.
    if (why != Why::Preempted) t.vruntime = std::max(t.vruntime, floor_ - granularity_ / 2);
    if (why == Why::Arrived) t.vruntime = std::max(t.vruntime, floor_);
  }
  void on_pop(Task& t, Us) override { floor_ = std::max(floor_, t.vruntime); }

 private:
  // What a microsecond of CPU time is charged at. Linux uses the same step: one nice
  // level is worth about 25%. Multiplying by 1.25 is exact in binary, while dividing by
  // a weight of 0.8 is not, and then rounding errors would decide between equals.
  static double cost(const Task& t) { return std::pow(1.25, t.spec.priority); }
  double granularity_;
  double floor_ = 0;
};

}  // namespace

const std::vector<std::string>& policy_names() {
  static const std::vector<std::string> names{"fcfs", "sjf", "srtf", "rr", "priority", "mlfq", "fair"};
  return names;
}

std::unique_ptr<Policy> make_policy(const std::string& name, const PolicyOptions& o) {
  if (name == "fcfs") return std::make_unique<Fcfs>();
  if (name == "sjf") return std::make_unique<ShortestFirst>(false);
  if (name == "srtf") return std::make_unique<ShortestFirst>(true);
  if (name == "rr") return std::make_unique<RoundRobin>(o.quantum);
  if (name == "priority") return std::make_unique<Priority>(o);
  if (name == "mlfq") return std::make_unique<Mlfq>(o);
  if (name == "fair") return std::make_unique<Fair>(o.quantum);
  throw std::invalid_argument("unknown scheduling policy '" + name + "'");
}

// -------------------------------------------------------------------- results

void RunResult::add_segment(int task, Us start, Us end) {
  if (end <= start) return;
  if (!timeline.empty() && timeline.back().task == task && timeline.back().end == start) timeline.back().end = end;
  else timeline.push_back({task, start, end});
}

Json to_json(const RunResult& r, double scale) {
  auto ms = [&](Us t) { return std::round(static_cast<double>(t) / 1000 / scale * 1000) / 1000; };
  Json tasks = Json::array(), timeline = Json::array();
  double waiting = 0, turnaround = 0, response = 0, sum = 0, sum_of_squares = 0;
  Us first = kForever, last = 0, busy = 0, needed = 0;
  for (auto& t : r.tasks) {
    Us turn = t.finish - t.spec.arrival;
    waiting += ms(t.waiting);
    turnaround += ms(turn);
    response += ms(t.first_run - t.spec.arrival);
    needed += t.spec.burst;
    first = std::min(first, t.spec.arrival);
    last = std::max(last, t.finish);
    // Progress rate: 1 means it ran as if it had the machine to itself.
    double rate = turn > 0 ? static_cast<double>(t.spec.burst + t.spec.io_total()) / static_cast<double>(turn) : 1;
    sum += rate;
    sum_of_squares += rate * rate;
    tasks.push(Json::object({{"name", t.spec.name}, {"arrival", ms(t.spec.arrival)}, {"burst", ms(t.spec.burst)},
                             {"priority", t.spec.priority}, {"start", ms(t.first_run)}, {"finish", ms(t.finish)},
                             {"waiting", ms(t.waiting)}, {"turnaround", ms(turn)},
                             {"response", ms(t.first_run - t.spec.arrival)}}));
  }
  for (auto& s : r.timeline) {
    busy += s.end - s.start;
    timeline.push(Json::object({{"task", s.task}, {"start", ms(s.start)}, {"end", ms(s.end)}}));
  }
  double n = static_cast<double>(std::max<size_t>(r.tasks.size(), 1));
  double span = static_cast<double>(std::max<Us>(last - first, 1));
  return Json::object({
      {"policy", r.policy}, {"tasks", tasks}, {"timeline", timeline}, {"switches", r.switches},
      {"avg_waiting", waiting / n}, {"avg_turnaround", turnaround / n}, {"avg_response", response / n},
      {"throughput", static_cast<double>(r.tasks.size()) / (span / 1e6 / scale)},  // tasks per second
      {"cpu_use", 100 * static_cast<double>(busy) / span},
      // Jain's index: 1 when everyone progressed equally, 1/n when one task got it all.
      {"fairness", sum_of_squares > 0 ? sum * sum / (n * sum_of_squares) : 1},
      {"makespan", ms(last)},
      // In a real run, other programs may use the same CPU. Our tasks then need longer
      // than their burst, and this is the share of the time that they did not get.
      {"interference", busy > needed ? 100 * (1 - static_cast<double>(needed) / static_cast<double>(busy)) : 0},
  });
}

std::vector<TaskSpec> tasks_from_json(const Json& request, double scale) {
  std::vector<TaskSpec> out;
  auto us = [&](const Json& value) {
    double ms = value.num();
    if (!(ms >= 0) || ms > 1e6) throw std::invalid_argument("times must be between 0 and 1000000 ms");
    return static_cast<Us>(std::llround(ms * 1000 * scale));
  };
  for (auto& item : request["tasks"].items()) {
    TaskSpec t;
    t.name = item["name"].str("P" + std::to_string(out.size() + 1)).substr(0, 24);
    t.arrival = us(item["arrival"]);
    t.burst = us(item["burst"]);
    t.priority = static_cast<int>(std::clamp<int64_t>(item["priority"].integer(), 0, 99));
    t.io_every = us(item["io_every"]);
    t.io_time = us(item["io_time"]);
    if (t.burst <= 0) throw std::invalid_argument("'" + t.name + "' needs a burst time above 0");
    out.push_back(std::move(t));
  }
  if (out.empty()) throw std::invalid_argument("add at least one process");
  if (out.size() > 20) throw std::invalid_argument("at most 20 processes");
  return out;
}

PolicyOptions options_from_json(const Json& r, double scale) {
  auto us = [&](const char* key, double fallback) {
    double ms = r[key].num(fallback);
    if (!(ms >= 0) || ms > 1e6) throw std::invalid_argument(std::string(key) + " must be between 0 and 1000000 ms");
    return static_cast<Us>(std::llround(ms * 1000 * scale));
  };
  PolicyOptions o;
  o.quantum = us("quantum", 4);
  if (o.quantum <= 0) throw std::invalid_argument("the time quantum must be above 0");
  o.preemptive = r["preemptive"].boolean(true);
  o.aging = us("aging", 0);
  o.boost = us("boost", 0);
  return o;
}

}  // namespace nexus
