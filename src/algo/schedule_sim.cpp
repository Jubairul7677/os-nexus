#include "algo/schedule_sim.hpp"

#include <algorithm>
#include <numeric>
#include <stdexcept>

namespace nexus {

RunResult simulate(const std::string& name, const PolicyOptions& options, const std::vector<TaskSpec>& specs) {
  auto policy = make_policy(name, options);
  RunResult result;
  result.policy = name;
  Us total = 0;
  // The clock advances in the largest step that still hits every event exactly.
  Us step = options.quantum;
  for (auto& spec : specs) {
    Task t;
    t.id = static_cast<int>(result.tasks.size());
    t.spec = spec;
    result.tasks.push_back(t);
    total += spec.burst + spec.arrival + spec.io_total();
    for (Us time : {spec.arrival, spec.burst, spec.io_every, spec.io_time}) step = std::gcd(step, time);
  }
  step = std::min<Us>(std::gcd(step, 1000), 1000);
  if (total / step > 500'000) throw std::invalid_argument("this workload is too long to simulate");

  std::vector<Us> wake_at(specs.size(), -1);   // when a task's I/O completes
  std::vector<Us> since_io(specs.size(), 0);   // CPU time since its last I/O
  std::vector<bool> arrived(specs.size(), false);
  Task* running = nullptr;
  Task* last = nullptr;
  size_t finished = 0;

  for (Us now = 0;; now += step) {
    // New arrivals queue up before a task that is preempted at the same instant. This
    // is the convention textbooks use for Round Robin.
    for (auto& t : result.tasks) {
      size_t i = static_cast<size_t>(t.id);
      if (!arrived[i] && t.spec.arrival <= now) {
        arrived[i] = true;
        policy->push(t, Why::Arrived, now);
      } else if (wake_at[i] >= 0 && wake_at[i] <= now) {
        wake_at[i] = -1;
        policy->push(t, Why::Woken, now);
      }
    }
    if (running) {
      size_t i = static_cast<size_t>(running->id);
      if (running->remaining() == 0) {
        running->finish = now;
        ++finished;
        running = nullptr;
      } else if (running->spec.io_every && since_io[i] >= running->spec.io_every) {
        since_io[i] = 0;
        wake_at[i] = now + running->spec.io_time;
        running = nullptr;
      } else if (policy->slice(*running) <= 0 || policy->should_preempt(*running, now)) {
        policy->push(*running, Why::Preempted, now);
        running = nullptr;
      }
    }
    if (finished == result.tasks.size()) return result;
    if (!running) {
      running = policy->pop(now);
      if (running && last && running != last) ++result.switches;
      if (running) last = running;
    }
    if (running) {
      running->cpu_used += step;
      running->slice_used += step;
      since_io[static_cast<size_t>(running->id)] += step;
      policy->charge(*running, step, now);
      result.add_segment(running->id, now, now + step);
    }
  }
}

}  // namespace nexus
