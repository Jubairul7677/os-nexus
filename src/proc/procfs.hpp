// Reads process and system information from /proc, the kernel's text interface.
#pragma once

#include <sys/types.h>

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace nexus {

// The parts of the kernel's process control block that we show.
struct ProcInfo {
  pid_t pid = 0;
  pid_t ppid = 0;
  std::string name;
  char state = '?';        // R running, S sleeping, D disk wait, T stopped, Z zombie
  int threads = 0;
  int nice = 0;
  uint64_t cpu_ticks = 0;  // user + kernel time
  uint64_t start_ticks = 0;  // since boot; (pid, start_ticks) identifies a process for good
  uint64_t memory = 0;     // resident bytes
  uint64_t minor_faults = 0;
  uint64_t major_faults = 0;
  uid_t uid = 0;
  bool kernel_thread = false;
};

std::vector<pid_t> list_pids();
std::optional<ProcInfo> read_process(pid_t pid);
std::vector<std::string> read_cmdline(pid_t pid);
std::vector<std::string> read_environ(pid_t pid);
std::string read_cwd(pid_t pid);

// Parses the text of /proc/<pid>/stat. Separate so that it can be unit tested.
std::optional<ProcInfo> parse_stat(const std::string& text);

// All descendants of `root` (not including it) within a list of processes.
std::vector<pid_t> descendants(const std::vector<ProcInfo>& all, pid_t root);

struct SystemInfo {
  uint64_t cpu_total = 0;  // ticks since boot, all CPUs together
  uint64_t cpu_idle = 0;
  uint64_t memory_total = 0;
  uint64_t memory_available = 0;
  uint64_t swap_total = 0;
  uint64_t swap_free = 0;
  uint64_t disk_used = 0;
  uint64_t disk_free = 0;  // for ordinary users; a reserve for root is left out, as in df
  double load1 = 0;
  double pressure_cpu = -1;     // % of time some task waited, -1 if the kernel has no PSI
  double pressure_memory = -1;
  double uptime = 0;
};
SystemInfo read_system();

int cpu_count();
long ticks_per_second();

}  // namespace nexus
