#include "daemon/service.hpp"

#include <algorithm>

namespace nexus {

const char* to_string(State state) {
  switch (state) {
    case State::Stopped: return "stopped";
    case State::Waiting: return "waiting";
    case State::Starting: return "starting";
    case State::Running: return "running";
    case State::Paused: return "paused";
    case State::Stopping: return "stopping";
    case State::Backoff: return "backoff";
    case State::Finished: return "finished";
    case State::Failed: return "failed";
  }
  return "?";
}

bool can_change(State from, State to) {
  using enum State;
  switch (from) {
    case Stopped: return to == Waiting || to == Starting || to == Running || to == Failed;  // Running: attach
    case Waiting: return to == Starting || to == Stopped || to == Failed;
    case Starting: return to == Running || to == Stopping || to == Backoff || to == Finished || to == Failed;
    case Running: return to == Paused || to == Stopping || to == Backoff || to == Finished || to == Failed;
    case Paused: return to == Running || to == Stopping || to == Backoff || to == Finished || to == Failed;
    case Stopping: return to == Stopped || to == Failed;
    case Backoff: return to == Starting || to == Stopped || to == Failed;
    case Finished: case Failed: return to == Stopped;
  }
  return false;
}

Millis backoff_delay(const RestartRules& rules, int failures) {
  Millis delay = rules.delay;
  for (int i = 1; i < failures && delay < rules.max_delay; ++i) delay *= 2;
  return std::min(delay, rules.max_delay);
}

}  // namespace nexus
