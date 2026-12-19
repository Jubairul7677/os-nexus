#include "daemon/real_run.hpp"

#include <sched.h>
#include <signal.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>

#include "proc/procfs.hpp"
#include "proc/spawn.hpp"
#include "util/sys.hpp"

namespace nexus {

namespace {

constexpr std::chrono::milliseconds kTick{2};  // how often the dispatcher looks

Us clock_us(clockid_t clock) {
  timespec ts{};
  return ::clock_gettime(clock, &ts) == 0 ? ts.tv_sec * 1'000'000LL + ts.tv_nsec / 1000 : -1;
}

// Runs in the worker process, which is a copy of the multi-threaded daemon. Only
// async-signal-safe calls are allowed here, see proc/sandbox.hpp.
[[noreturn]] void worker_main(Us burst, Us io_every, Us io_time, int gate, int cpu) {
  ::prctl(PR_SET_PDEATHSIG, SIGKILL);
  ::prctl(PR_SET_NAME, "nexus-worker");
  cpu_set_t set;
  CPU_ZERO(&set);
  CPU_SET(static_cast<size_t>(cpu), &set);
  ::sched_setaffinity(0, sizeof set, &set);
  // Keep only the gate, or we would hold the daemon's connections open.
  ::dup2(gate, 0);
  ::syscall(SYS_close_range, 1U, ~0U, 0U);

  char byte;
  if (::read(0, &byte, 1) != 1) ::_exit(1);
  // Progress is measured in CPU time, so being stopped does not count as work.
  const Us base = clock_us(CLOCK_PROCESS_CPUTIME_ID);
  Us next_io = io_every;
  for (;;) {
    Us used = clock_us(CLOCK_PROCESS_CPUTIME_ID) - base;
    if (used >= burst) ::_exit(0);
    if (io_every && used >= next_io) {
      next_io += io_every;
      timespec wait{io_time / 1'000'000, io_time % 1'000'000 * 1000};
      while (::nanosleep(&wait, &wait) != 0 && errno == EINTR) {}
    }
    for (int i = 0; i < 2000; ++i) __asm__ volatile("");  // work that is not optimized away
  }
}

}  // namespace

RealRun::RealRun(EventLoop& loop, const std::string& policy, const PolicyOptions& options, const std::vector<TaskSpec>& specs, Done done)
    : loop_(loop), policy_(policy == "linux" ? nullptr : make_policy(policy, options)), done_(std::move(done)) {
  result_.policy = policy;
  for (auto& spec : specs) {
    Task t;
    t.id = static_cast<int>(result_.tasks.size());
    t.spec = spec;
    result_.tasks.push_back(t);
  }
  workers_.resize(specs.size());
  // The last allowed CPU: the first ones usually handle more of the system's work.
  cpu_set_t allowed;
  CPU_ZERO(&allowed);
  ::sched_getaffinity(0, sizeof allowed, &allowed);
  int cpu = 0;
  for (int i = 0; i < CPU_SETSIZE; ++i)
    if (CPU_ISSET(static_cast<size_t>(i), &allowed)) cpu = i;
  for (size_t i = 0; i < specs.size(); ++i) create_worker(i, cpu);
  origin_ = monotonic_us();
  tick();
}

RealRun::~RealRun() {
  loop_.cancel(timer_);
  for (auto& w : workers_)
    if (w.pid > 0) ::kill(w.pid, SIGKILL);
}

void RealRun::create_worker(size_t i, int cpu) {
  const TaskSpec& spec = result_.tasks[i].spec;
  Pipe gate = make_pipe();
  pid_t pid = raw_fork();
  if (pid < 0) throw_errno("create worker process");
  if (pid == 0) worker_main(spec.burst, spec.io_every, spec.io_time, gate.read_end.get(), cpu);
  workers_[i].pid = pid;
  workers_[i].gate = std::move(gate.write_end);
  ::clock_getcpuclockid(pid, &workers_[i].clock);
}

Us RealRun::now() const { return monotonic_us() - origin_; }

bool RealRun::is_sleeping(size_t i) const {
  auto info = read_process(workers_[i].pid);
  return info && info->state == 'S';
}

// CPU time the worker has used since the last call.
Us RealRun::read_cpu(size_t i) {
  Us total = clock_us(workers_[i].clock);
  if (total < 0) return 0;  // it has just ended
  return std::max<Us>(total - std::exchange(workers_[i].cpu_seen, total), 0);
}

void RealRun::let_run(size_t i) {
  if (workers_[i].gate) {
    workers_[i].cpu_seen = std::max<Us>(clock_us(workers_[i].clock), 0);  // set-up does not count
    [[maybe_unused]] ssize_t n = ::write(workers_[i].gate.get(), "g", 1);
    workers_[i].gate.reset();
  } else {
    ::kill(workers_[i].pid, SIGCONT);
  }
}

void RealRun::tick() {
  Us t = now();
  for (auto& task : result_.tasks) {
    Worker& w = workers_[static_cast<size_t>(task.id)];
    if (!w.arrived && task.spec.arrival <= t) {
      w.arrived = true;
      if (policy_) policy_->push(task, Why::Arrived, t);
      else let_run(static_cast<size_t>(task.id));
    } else if (policy_ && w.blocked && w.pid > 0 && !is_sleeping(static_cast<size_t>(task.id))) {
      // Its "I/O" is done and it would run on by itself. It has to queue up instead.
      w.blocked = false;
      ::kill(w.pid, SIGSTOP);
      policy_->push(task, Why::Woken, t);
    }
  }
  if (!policy_) {
    measure_linux(t);
  } else {
    if (running_) {
      size_t i = static_cast<size_t>(running_->id);
      Us used = read_cpu(i);
      running_->cpu_used += used;
      running_->slice_used += used;
      policy_->charge(*running_, used, t);
      if (running_->spec.io_every && is_sleeping(i)) {
        workers_[i].blocked = true;  // it gave up the CPU by itself
        result_.add_segment(running_->id, running_since_, t);
        running_ = nullptr;
      } else if (policy_->slice(*running_) <= 0 || policy_->should_preempt(*running_, t)) {
        stop_running(t);
      }
    }
    dispatch(t);
  }
  previous_tick_ = t;
  timer_ = loop_.after(kTick, [this] { tick(); });
}

void RealRun::stop_running(Us t) {
  Task* task = std::exchange(running_, nullptr);
  ::kill(workers_[static_cast<size_t>(task->id)].pid, SIGSTOP);
  result_.add_segment(task->id, running_since_, t);
  policy_->push(*task, Why::Preempted, t);
}

void RealRun::dispatch(Us t) {
  if (running_) return;
  running_ = policy_->pop(t);
  if (!running_) return;
  running_since_ = t;
  if (last_ && last_ != running_) ++result_.switches;
  last_ = running_;
  let_run(static_cast<size_t>(running_->id));
}

// Linux decides by itself. We only see afterwards who received the CPU time, and draw
// each tick for the task that got most of it.
void RealRun::measure_linux(Us t) {
  int busiest = -1;
  Us most = 0;
  for (auto& task : result_.tasks) {
    size_t i = static_cast<size_t>(task.id);
    if (!workers_[i].arrived || workers_[i].pid < 0) continue;
    Us used = read_cpu(i);
    task.cpu_used += used;
    if (used > 0 && task.first_run < 0) task.first_run = previous_tick_ > task.spec.arrival ? previous_tick_ : task.spec.arrival;
    if (used > most) {
      most = used;
      busiest = task.id;
    }
  }
  if (busiest < 0) return;
  Task* task = &result_.tasks[static_cast<size_t>(busiest)];
  if (last_ && last_ != task) ++result_.switches;
  last_ = task;
  result_.add_segment(busiest, previous_tick_, t);
}

bool RealRun::on_child_exit(pid_t pid) {
  auto it = std::find_if(workers_.begin(), workers_.end(), [&](const Worker& w) { return w.pid == pid; });
  if (it == workers_.end()) return false;
  Task& task = result_.tasks[static_cast<size_t>(it - workers_.begin())];
  Us t = now();
  it->pid = -1;
  it->blocked = false;
  task.finish = t;
  if (task.first_run < 0) task.first_run = task.spec.arrival;
  ++finished_;
  if (policy_) {
    if (running_ == &task) {
      result_.add_segment(task.id, running_since_, t);
      running_ = nullptr;
    }
    dispatch(t);
  } else {
    task.waiting = std::max<Us>(t - task.spec.arrival - task.spec.burst - task.spec.io_total(), 0);
    if (last_ != &task || previous_tick_ < t) result_.add_segment(task.id, previous_tick_, t);
    previous_tick_ = t;
  }
  if (finished_ == workers_.size()) {
    loop_.cancel(timer_);
    // The callback usually destroys this object, so run it from the loop.
    loop_.post([done = std::move(done_), result = std::move(result_)]() mutable { done(std::move(result)); });
  }
  return true;
}

}  // namespace nexus
