// Runs a scheduling policy against a virtual clock on one imaginary CPU.
#pragma once

#include "algo/scheduler.hpp"

namespace nexus {

// Throws std::invalid_argument if the workload is too long to simulate.
RunResult simulate(const std::string& policy, const PolicyOptions& options, const std::vector<TaskSpec>& specs);

}  // namespace nexus
