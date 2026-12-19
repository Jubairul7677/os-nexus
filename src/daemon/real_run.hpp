// Applies a scheduling policy to real processes.
//
// Every task becomes a process that burns CPU time, and all of them are pinned to one
// CPU. The dispatcher then plays the role of the kernel's scheduler from user space: it
// lets exactly one of them run and stops the others with SIGSTOP and SIGCONT.
//
// With the policy "linux" it does not interfere and only measures, which shows how the
// kernel's own scheduler treats the same workload.
#pragma once

#include <sys/types.h>

#include <functional>
#include <memory>
#include <vector>

#include "algo/scheduler.hpp"
#include "core/event_loop.hpp"
#include "util/fd.hpp"

namespace nexus {

class RealRun {
 public:
  using Done = std::function<void(RunResult)>;

  RealRun(EventLoop& loop, const std::string& policy, const PolicyOptions& options, const std::vector<TaskSpec>& specs, Done done);
  ~RealRun();  // kills any worker that is left
  RealRun(const RealRun&) = delete;
  RealRun& operator=(const RealRun&) = delete;

  bool on_child_exit(pid_t pid);  // false if it is not one of ours

 private:
  struct Worker {
    pid_t pid = -1;
    UniqueFd gate;          // writing one byte lets the worker begin
    clockid_t clock{};      // the CPU time of this process
    Us cpu_seen = 0;
    bool arrived = false;
    bool blocked = false;   // sleeping, as if waiting for I/O
  };

  void create_worker(size_t i, int cpu);
  void tick();
  void dispatch(Us now);
  void stop_running(Us now);
  void let_run(size_t i);
  Us read_cpu(size_t i);
  bool is_sleeping(size_t i) const;
  void measure_linux(Us now);
  Us now() const;

  EventLoop& loop_;
  std::unique_ptr<Policy> policy_;  // null: leave it to Linux
  Done done_;
  RunResult result_;
  std::vector<Worker> workers_;
  Task* running_ = nullptr;
  Task* last_ = nullptr;
  Us running_since_ = 0;
  Us previous_tick_ = 0;
  Us origin_ = 0;
  size_t finished_ = 0;
  EventLoop::TimerId timer_{};
};

}  // namespace nexus
