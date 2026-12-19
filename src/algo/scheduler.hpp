// CPU scheduling policies, independent of what they schedule.
//
// The same policy objects drive the simulator (algo/schedule_sim) and the real
// processes (daemon/real_run), so any difference between the two results comes from the
// operating system and not from a different implementation.
//
// Every policy here answers one question: which ready task has the lowest rank?
//   FCFS, Round Robin  all equal, so the queue order decides
//   SJF, SRTF          rank = remaining CPU time
//   Priority           rank = priority, minus a bonus for waiting (aging)
//   MLFQ               rank = queue level
//   Fair               rank = weighted CPU time received so far (like Linux CFS)
#pragma once

#include <cstdint>
#include <limits>
#include <memory>
#include <string>
#include <vector>

#include "util/json.hpp"

namespace nexus {

using Us = int64_t;  // microseconds
constexpr Us kForever = std::numeric_limits<Us>::max();

struct TaskSpec {
  std::string name;
  Us arrival = 0;
  Us burst = 0;      // total CPU time needed
  int priority = 0;  // smaller number = more important
  Us io_every = 0;   // after this much CPU time it waits for I/O... (0 = never)
  Us io_time = 0;    // ...for this long
  // Total time spent on I/O. None is needed after the last bit of work.
  Us io_total() const { return io_every > 0 && burst > 0 ? (burst - 1) / io_every * io_time : 0; }
};

struct Task {
  int id = 0;
  TaskSpec spec;
  Us cpu_used = 0;
  Us slice_used = 0;   // since it was last put on the CPU
  Us ready_since = 0;
  Us waiting = 0;      // total time spent ready but not running
  Us first_run = -1;
  Us finish = -1;
  // Policy bookkeeping
  int bonus = 0;       // Priority: levels gained by aging, fixed while it runs
  int level = 0;       // MLFQ queue
  Us level_used = 0;   // MLFQ: CPU time used at this level
  int64_t epoch = 0;   // MLFQ: which boost period `level` belongs to
  double vruntime = 0; // Fair
  Us remaining() const { return spec.burst > cpu_used ? spec.burst - cpu_used : 0; }
};

struct PolicyOptions {
  Us quantum = 4000;
  bool preemptive = true;  // Priority only
  Us aging = 0;            // Priority: gain one level per this much waiting (0 = off)
  Us boost = 0;            // MLFQ: move everything back to the top this often (0 = off)
};

enum class Why { Arrived, Preempted, Woken };

class Policy {
 public:
  virtual ~Policy() = default;

  void push(Task& task, Why why, Us now);
  Task* pop(Us now);  // nullptr if nothing is ready
  bool empty() const { return ready_.empty(); }

  // Should the running task make way for one that is ready?
  bool should_preempt(const Task& running, Us now) const;
  // How much longer may it run before the next task gets a turn?
  virtual Us slice(const Task&) const { return kForever; }
  // Tells the policy that `task` has just used `used` of CPU time.
  virtual void charge(Task&, Us /*used*/, Us /*now*/) {}

 protected:
  virtual double rank(const Task&, Us now) const = 0;  // lowest first, ties in queue order
  virtual bool preempts_by_rank() const { return false; }
  virtual double margin() const { return 0; }  // how much better it must be to preempt
  virtual void on_push(Task&, Why, Us /*now*/) {}
  virtual void on_pop(Task&, Us /*now*/) {}

  std::vector<Task*> ready_;

 private:
  size_t best(Us now) const;
};

// name: fcfs, sjf, srtf, rr, priority, mlfq or fair. Throws std::invalid_argument.
std::unique_ptr<Policy> make_policy(const std::string& name, const PolicyOptions& options);
const std::vector<std::string>& policy_names();

// ---------------------------------------------------------------------- results

struct Segment {  // one block of the Gantt chart
  int task;
  Us start;
  Us end;
};

struct RunResult {
  std::string policy;
  std::vector<Task> tasks;
  std::vector<Segment> timeline;
  int switches = 0;

  void add_segment(int task, Us start, Us end);  // joins adjacent blocks of one task
};

// Averages, throughput, CPU use and fairness. Times are in milliseconds, divided by
// `scale` (real runs are stretched, so that their results compare with the simulation).
Json to_json(const RunResult& result, double scale = 1);

// Reads {"tasks": [{"name","arrival","burst","priority","io_every","io_time"}]}, in
// milliseconds. Throws std::invalid_argument.
std::vector<TaskSpec> tasks_from_json(const Json& request, double scale = 1);
PolicyOptions options_from_json(const Json& request, double scale = 1);

}  // namespace nexus
