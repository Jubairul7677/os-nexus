// Watches the measurements and points out problems, with a suggested fix.
//
// The rules only look at behaviour over time, never at a single reading, and nothing
// is changed unless the user presses the button.
#pragma once

#include <deque>
#include <map>
#include <string>
#include <vector>

#include "daemon/sampler.hpp"
#include "util/json.hpp"

namespace nexus {

struct Advice {
  std::string id;        // stays the same while the problem lasts
  std::string severity;  // info, warning, error
  std::string title;
  std::string evidence;  // the numbers behind it
  std::string advice;
  std::string button;    // empty if there is nothing to click
  Json action;           // the request that the button sends
  int64_t since_ms = 0;
};
Json to_json(const Advice& advice);

// How well do points at equal distances fit a straight line?
struct Trend {
  double slope = 0;      // per step
  double r_squared = 0;  // 1 = a perfect line
};
Trend fit_line(const std::deque<double>& values);

class Optimizer {
 public:
  struct ServiceFacts {
    std::string name;
    std::string state;
    pid_t pid;
    int restarts;
    std::string last_exit;
    uint64_t memory_limit;
  };

  // Call once per snapshot. Returns the advice that was not there before.
  std::vector<Advice> observe(const Snapshot& snapshot, const std::vector<ServiceFacts>& services);
  const std::map<std::string, Advice>& current() const { return current_; }

 private:
  struct History {
    uint64_t start_ticks = 0;
    std::deque<double> cpu;     // last 15 samples
    std::deque<double> memory;  // last 60 samples
    int zombie_samples = 0;
  };

  std::map<pid_t, History> history_;
  std::map<std::string, Advice> current_;
};

}  // namespace nexus
