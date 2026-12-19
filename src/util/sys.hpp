// Small helpers around system calls: turning errno into exceptions, and reading or
// writing the tiny text files that /proc and cgroups are made of.
#pragma once

#include <sys/types.h>

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include "util/fd.hpp"

namespace nexus {

// Throws std::system_error built from the current errno.
[[noreturn]] void throw_errno(const std::string& what);

// Passes a successful syscall result through and throws on -1.
template <typename T>
T check(T result, const std::string& what) {
  if (result == static_cast<T>(-1)) throw_errno(what);
  return result;
}

std::optional<std::string> read_file(const std::string& path);
bool write_file(const std::string& path, std::string_view text);  // false + errno on failure

struct Pipe {
  UniqueFd read_end;
  UniqueFd write_end;
};
Pipe make_pipe();  // both ends are close-on-exec

void set_nonblocking(int fd);

// Thin wrappers for calls that glibc only gained recently.
int pidfd_open(pid_t pid);
int pidfd_send_signal(int pidfd, int signal);

// Directories the daemon and client agree on.
std::string default_runtime_dir(uid_t uid);
std::string default_socket_path();  // honours $NEXUS_SOCKET

int64_t monotonic_us();
int64_t wall_ms();

}  // namespace nexus
