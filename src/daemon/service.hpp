// One managed service: its state machine and everything the supervisor knows about it.
#pragma once

#include <deque>
#include <memory>
#include <optional>
#include <string>

#include "core/event_loop.hpp"
#include "proc/cgroup.hpp"
#include "proc/config.hpp"
#include "util/fd.hpp"

namespace nexus {

enum class State {
  Stopped,   // not running, and not meant to be
  Waiting,   // wants to start, but something it needs is not ready yet
  Starting,  // process created, not ready yet
  Running,
  Paused,    // frozen: keeps its memory, gets no CPU
  Stopping,  // asked to stop, still alive
  Backoff,   // crashed, will be started again after a delay
  Finished,  // ended by itself, successfully
  Failed,    // crashed too often, or could not be started at all
};

const char* to_string(State state);
bool can_change(State from, State to);

inline bool has_process(State s) {
  return s == State::Starting || s == State::Running || s == State::Paused || s == State::Stopping;
}
// May services that need this one start?
inline bool satisfies_dependents(State s) {
  return s == State::Running || s == State::Paused || s == State::Finished;
}

// Wait before restart number `failures`: delay, 2x, 4x, ... up to max_delay.
Millis backoff_delay(const RestartRules& rules, int failures);

struct ExitStatus {
  int code = 0;
  int signal = 0;        // non-zero if a signal ended it
  bool known = true;     // false for attached processes: only a parent learns the code
  bool success() const { return known && code == 0 && signal == 0; }
};

struct LogLine {
  int64_t time_ms;
  std::string text;
};

struct Service {
  ServiceConfig config;
  std::optional<ServiceConfig> next_config;  // from a reload, used at the next start
  bool from_file = false;
  bool wanted = false;            // should it be up? The supervisor works towards this
  bool restart_requested = false;
  State state = State::Stopped;

  pid_t pid = -1;
  bool has_init = false;
  bool attached = false;          // we did not start it, so it is not our child
  UniqueFd pidfd, exec_status, ready, output;
  std::unique_ptr<Cgroup> cgroup;
  std::optional<EventLoop::TimerId> timer;  // backoff, readiness or stop timeout

  int64_t started_ms = 0;
  int restarts = 0;
  std::deque<EventLoop::Clock::time_point> failures;  // recent ones, for the restart limit
  uint64_t oom_kills_before = 0;
  std::string exec_error;
  std::string last_exit;

  std::string partial_line;
  std::deque<LogLine> log;
};

}  // namespace nexus
