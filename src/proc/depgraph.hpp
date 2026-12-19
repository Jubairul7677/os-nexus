// Start order for services that depend on each other.
#pragma once

#include <map>
#include <string>
#include <vector>

namespace nexus {

// name -> the names it depends on
using DependencyGraph = std::map<std::string, std::vector<std::string>>;

// Dependencies come before dependents. Throws std::runtime_error on an unknown name or
// on a cycle, and prints the cycle: "a -> b -> a".
std::vector<std::string> start_order(const DependencyGraph& graph);

}  // namespace nexus
