#include "proc/cgroup.hpp"

#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <sstream>

#include "util/sys.hpp"
#include "util/text.hpp"

namespace nexus {

namespace {

// Finds "key value" in a flat key-value file such as cpu.stat.
uint64_t keyed_value(const std::string& path, const std::string& wanted) {
  auto text = read_file(path);
  if (!text) return 0;
  std::istringstream in(*text);
  std::string key;
  uint64_t value = 0;
  while (in >> key >> value)
    if (key == wanted) return value;
  return 0;
}

uint64_t single_value(const std::string& path) {
  auto text = read_file(path);
  return text ? std::strtoull(text->c_str(), nullptr, 10) : 0;
}

// rmdir() fails with EBUSY until the killed processes are really gone.
void remove_group(const std::string& path) {
  write_file(path + "/cgroup.kill", "1");
  for (int attempt = 0; attempt < 50 && ::rmdir(path.c_str()) != 0 && errno == EBUSY; ++attempt) ::usleep(2000);
}

}  // namespace

CgroupStats read_cgroup_stats(const std::string& path) {
  CgroupStats s;
  s.cpu_us = keyed_value(path + "/cpu.stat", "usage_usec");
  s.memory = single_value(path + "/memory.current");
  s.pids = static_cast<int>(single_value(path + "/pids.current"));
  return s;
}

Cgroup::~Cgroup() { remove_group(path_); }

std::vector<std::string> Cgroup::apply(const Limits& limits) {
  std::vector<std::string> problems;
  auto set = [&](const char* file, const std::string& value, const char* what) {
    if (!write_file(path_ + "/" + file, value))
      problems.push_back(std::string(what) + " not enforced: " +
                         (errno == ENOENT ? "its cgroup controller is not available here" : std::strerror(errno)));
  };
  if (limits.memory) {
    set("memory.max", std::to_string(limits.memory), "memory limit");
    // Without this the kernel would move the excess to swap instead of stopping it.
    write_file(path_ + "/memory.swap.max", "0");
    // Kill the whole service, not one random process out of it.
    write_file(path_ + "/memory.oom.group", "1");
  }
  if (limits.cpu > 0) {
    // "50000 100000": may run for 50 ms out of every 100 ms.
    constexpr long kPeriodUs = 100'000;
    long quota = std::max(1000L, static_cast<long>(limits.cpu * static_cast<double>(kPeriodUs)));
    set("cpu.max", std::to_string(quota) + " " + std::to_string(kPeriodUs), "CPU limit");
  }
  if (limits.pids) set("pids.max", std::to_string(limits.pids), "process limit");
  return problems;
}

bool Cgroup::add(pid_t pid) { return write_file(path_ + "/cgroup.procs", std::to_string(pid)); }
bool Cgroup::kill_all() { return write_file(path_ + "/cgroup.kill", "1"); }
bool Cgroup::freeze(bool frozen) { return write_file(path_ + "/cgroup.freeze", frozen ? "1" : "0"); }

std::vector<pid_t> Cgroup::members() const {
  std::vector<pid_t> out;
  if (auto text = read_file(path_ + "/cgroup.procs"))
    for (auto& word : split_words(*text)) out.push_back(std::atoi(word.c_str()));
  return out;
}

uint64_t Cgroup::oom_kills() const { return keyed_value(path_ + "/memory.events", "oom_kill"); }

CgroupRoot::CgroupRoot(const std::string& name) {
  // Find where cgroup v2 is mounted: the line whose filesystem type is "cgroup2".
  std::string mount;
  if (auto text = read_file("/proc/self/mountinfo")) {
    std::istringstream in(*text);
    for (std::string line; std::getline(in, line);)
      if (line.find(" - cgroup2 ") != std::string::npos) mount = split_words(line).at(4);
  }
  if (mount.empty()) {
    note_ = "this system has no cgroup v2, so limits are off";
    return;
  }
  bool ok = ::geteuid() == 0 ? use_system_root(mount, name) : use_own_group(mount);
  if (!ok) {
    path_.clear();
    return;
  }
  if (auto text = read_file(path_ + "/cgroup.subtree_control")) controllers_ = split_words(*text);
  std::vector<std::string> missing;
  for (const char* c : {"cpu", "memory", "pids"})
    if (!has(c)) missing.emplace_back(c);
  if (!missing.empty())
    note_ = "no " + join(missing, "/") + " controller available here, so those limits are off" +
            (::geteuid() ? " (start nexusd with sudo to get them)" : "");
}

bool CgroupRoot::use_system_root(const std::string& mount, const std::string& name) {
  path_ = mount + "/" + name;
  enable_controllers(mount);
  if (::mkdir(path_.c_str(), 0755) != 0) {
    if (errno != EEXIST) {
      note_ = "cannot create " + path_ + " (" + std::strerror(errno) + "), so limits are off";
      return false;
    }
    // Left over from a daemon that was killed: clean up its services first.
    if (DIR* dir = ::opendir(path_.c_str())) {
      while (dirent* entry = ::readdir(dir))
        if (entry->d_type == DT_DIR && entry->d_name[0] != '.') remove_group(path_ + "/" + entry->d_name);
      ::closedir(dir);
    }
  }
  enable_controllers(path_);
  return true;
}

// Without root we may only use a cgroup that was delegated to us, normally the one we
// were started in.
bool CgroupRoot::use_own_group(const std::string& mount) {
  auto text = read_file("/proc/self/cgroup");
  size_t at = text ? text->find("0::") : std::string::npos;
  if (at == std::string::npos) return false;
  path_ = mount + std::string(trim(text->substr(at + 3, text->find('\n', at) - at - 3)));
  if (path_.ends_with('/')) path_.pop_back();
  // A cgroup that hands controllers to its children must not contain processes
  // itself, so the daemon first moves into a child of its own.
  std::string own = path_ + "/nexusd";
  if ((::mkdir(own.c_str(), 0755) != 0 && errno != EEXIST) || !write_file(own + "/cgroup.procs", "0")) {
    ::rmdir(own.c_str());
    note_ = "no permission to create cgroups, so limits are off (start nexusd with sudo to get them)";
    return false;
  }
  enable_controllers(path_);
  return true;
}

void CgroupRoot::enable_controllers(const std::string& group) const {
  // One at a time, because a single unavailable controller fails the whole write.
  for (const char* c : {"+cpu", "+memory", "+pids"}) write_file(group + "/cgroup.subtree_control", c);
}

CgroupRoot::~CgroupRoot() {
  if (available() && ::geteuid() == 0) ::rmdir(path_.c_str());
}

bool CgroupRoot::has(const std::string& controller) const {
  return std::find(controllers_.begin(), controllers_.end(), controller) != controllers_.end();
}

std::unique_ptr<Cgroup> CgroupRoot::create(const std::string& name) const {
  if (!available()) return nullptr;
  std::string path = path_ + "/svc-" + name;
  if (::mkdir(path.c_str(), 0755) != 0) {
    if (errno != EEXIST) return nullptr;
    remove_group(path);
    if (::mkdir(path.c_str(), 0755) != 0) return nullptr;
  }
  return std::make_unique<Cgroup>(path);
}

}  // namespace nexus
