// Creating a process: clone3() with optional namespaces, set-up, then exec.
#pragma once

#include <sys/types.h>

#include <functional>
#include <string>
#include <vector>

#include "proc/config.hpp"
#include "util/fd.hpp"

namespace nexus {

struct SpawnRequest {
  std::vector<std::string> command;
  std::vector<std::string> env;  // the complete environment
  std::string directory;
  std::string user;              // empty = same as the daemon
  int nice = 0;
  uint64_t max_files = 0;
  Isolation isolation;
  int output_fd = -1;            // becomes stdout and stderr
  int ready_fd = -1;             // becomes fd 3
};

struct Spawned {
  pid_t pid = -1;
  UniqueFd pidfd;        // refers to this exact process, even if its pid is reused
  UniqueFd exec_status;  // EOF once exec succeeded, otherwise an ExecError
  bool has_init = false; // pid is our small init, and the service is its child
};

struct ExecError {
  int stage;
  int error;
};
std::string describe(const ExecError& error);

// `before_exec` runs in the daemon while the child is held back, so the child is in its
// cgroup before it executes a single instruction of the service.
// Throws std::system_error if no process could be created.
Spawned spawn(const SpawnRequest& request, const std::function<void(pid_t)>& before_exec);

// fork() without libc's bookkeeping, for use where only async-signal-safe calls are
// allowed. Returns 0 in the child.
pid_t raw_fork();

}  // namespace nexus
