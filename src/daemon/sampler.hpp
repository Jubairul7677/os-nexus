// Measures all processes once a second on its own thread.
//
// Reading /proc for hundreds of processes takes several milliseconds, which would
// delay the event loop. The thread publishes each result as an immutable snapshot:
// readers take a reference-counted pointer and never see a half-written one.
#pragma once

#include <condition_variable>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "proc/cgroup.hpp"
#include "proc/procfs.hpp"

namespace nexus {

struct ProcessSample : ProcInfo {
  double cpu = 0;  // percent of one CPU since the previous sample
  std::string command;
};

struct ServiceSample {
  double cpu = 0;
  uint64_t memory = 0;
  int pids = 0;
};

struct Snapshot {
  int64_t time_ms = 0;
  SystemInfo system;
  double cpu = 0;  // percent of all CPUs together
  std::vector<ProcessSample> processes;
  std::map<std::string, ServiceSample> services;
};

class Sampler {
 public:
  // A service to measure: by cgroup if it has one, else by its process tree.
  struct Target {
    std::string name;
    pid_t pid;
    std::string cgroup;
  };

  // `on_sample` is called on the sampler's thread.
  explicit Sampler(std::function<void()> on_sample, std::chrono::milliseconds interval = std::chrono::seconds(1));
  ~Sampler();

  void set_targets(std::vector<Target> targets);
  std::shared_ptr<const Snapshot> latest() const;

 private:
  void run();
  std::shared_ptr<Snapshot> measure(const std::vector<Target>& targets);

  std::function<void()> on_sample_;
  std::chrono::milliseconds interval_;

  mutable std::mutex mutex_;  // guards the next four
  std::condition_variable wake_;
  bool stopping_ = false;
  std::vector<Target> targets_;
  std::shared_ptr<const Snapshot> latest_;

  // Used only by the sampler's thread: the previous values, to compute differences.
  struct Previous {
    uint64_t start_ticks;
    uint64_t cpu_ticks;
    std::string command;
  };
  std::map<pid_t, Previous> previous_;
  std::map<std::string, uint64_t> previous_services_;
  uint64_t previous_total_ = 0;
  uint64_t previous_idle_ = 0;
  int64_t previous_time_us_ = 0;

  std::thread thread_;
};

}  // namespace nexus
