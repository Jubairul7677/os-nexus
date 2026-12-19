// Deadlocks: avoidance (Banker's algorithm), detection, and resource allocation graphs.
#pragma once

#include <string>
#include <vector>

#include "util/json.hpp"

namespace nexus {

using Row = std::vector<int>;     // one number per resource type
using Matrix = std::vector<Row>;  // one row per process

struct SafetyStep {
  int process;
  Row work;  // what is available after it has finished and returned everything
};

struct SafetyResult {
  bool safe = false;
  std::vector<SafetyStep> order;  // a safe sequence, as far as one exists
  std::vector<int> stuck;         // processes that could never finish
};

// Can every process finish, if each may still ask for `need`?
SafetyResult check_safety(const Row& available, const Matrix& allocation, const Matrix& need);

// Banker's algorithm: grant only if the state afterwards would still be safe.
struct RequestResult {
  bool granted = false;
  std::string reason;
  SafetyResult after;
};
RequestResult request_resources(const Row& available, const Matrix& allocation, const Matrix& need, int process, const Row& request);

// A resource allocation graph: process -> resource means "waits for", and
// resource -> process means "is held by".
struct Edge {
  std::string from;
  std::string to;
};
std::vector<std::string> find_cycle(const std::vector<Edge>& edges);  // empty if there is none

// Request handlers, see the API table in daemon/api.cpp.
Json run_banker(const Json& request);
Json run_detection(const Json& request);

}  // namespace nexus
