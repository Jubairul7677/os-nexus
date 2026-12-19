// Control groups (cgroup v2): how the kernel limits and tracks a *group* of processes.
//
// A cgroup is a directory. Putting a process into it means writing its pid to
// cgroup.procs, and every child it creates stays inside. Limits are set by writing to
// files such as memory.max. Nothing the service does can get it out of the group, so
// the group is also the only reliable way to find and kill everything it started.
#pragma once

#include <sys/types.h>

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "proc/config.hpp"

namespace nexus {

struct CgroupStats {
  uint64_t cpu_us = 0;
  uint64_t memory = 0;  // 0 if the memory controller is unavailable
  int pids = 0;
};

class Cgroup {
 public:
  explicit Cgroup(std::string path) : path_(std::move(path)) {}
  ~Cgroup();  // kills whatever is left and removes the directory
  Cgroup(const Cgroup&) = delete;
  Cgroup& operator=(const Cgroup&) = delete;

  // Returns the limits that could not be applied, with the reason.
  std::vector<std::string> apply(const Limits& limits);
  bool add(pid_t pid);
  bool kill_all();
  bool freeze(bool frozen);
  std::vector<pid_t> members() const;
  uint64_t oom_kills() const;  // how often the kernel killed for exceeding memory.max
  const std::string& path() const { return path_; }

 private:
  std::string path_;
};

CgroupStats read_cgroup_stats(const std::string& path);

class CgroupRoot {
 public:
  // Creates our own subtree. Never fails: without permission, available() is false
  // and the daemon carries on without limits.
  explicit CgroupRoot(const std::string& name);
  ~CgroupRoot();

  bool available() const { return !path_.empty(); }
  bool has(const std::string& controller) const;
  const std::string& note() const { return note_; }  // why something is unavailable
  const std::string& path() const { return path_; }
  std::unique_ptr<Cgroup> create(const std::string& name) const;

 private:
  bool use_system_root(const std::string& mount, const std::string& name);
  bool use_own_group(const std::string& mount);
  void enable_controllers(const std::string& group) const;

  std::string path_;
  std::string note_;
  std::vector<std::string> controllers_;
};

}  // namespace nexus
