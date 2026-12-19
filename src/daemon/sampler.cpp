#include "daemon/sampler.hpp"

#include <algorithm>
#include <set>

#include "util/sys.hpp"
#include "util/text.hpp"

namespace nexus {

Sampler::Sampler(std::function<void()> on_sample, std::chrono::milliseconds interval)
    : on_sample_(std::move(on_sample)), interval_(interval), latest_(std::make_shared<Snapshot>()), thread_([this] { run(); }) {}

Sampler::~Sampler() {
  {
    std::lock_guard lock(mutex_);
    stopping_ = true;
  }
  wake_.notify_one();
  thread_.join();
}

void Sampler::set_targets(std::vector<Target> targets) {
  std::lock_guard lock(mutex_);
  targets_ = std::move(targets);
}

std::shared_ptr<const Snapshot> Sampler::latest() const {
  std::lock_guard lock(mutex_);
  return latest_;
}

void Sampler::run() {
  std::unique_lock lock(mutex_);
  while (!stopping_) {
    auto targets = targets_;
    lock.unlock();  // measure without holding the lock
    std::shared_ptr<const Snapshot> snapshot = measure(targets);
    lock.lock();
    latest_ = std::move(snapshot);
    lock.unlock();
    on_sample_();
    lock.lock();
    // Sleeps for one interval, but wakes at once when the daemon shuts down.
    wake_.wait_for(lock, interval_, [&] { return stopping_; });
  }
}

std::shared_ptr<Snapshot> Sampler::measure(const std::vector<Target>& targets) {
  auto snap = std::make_shared<Snapshot>();
  snap->time_ms = wall_ms();
  snap->system = read_system();
  int64_t now = monotonic_us();
  double seconds = previous_time_us_ ? static_cast<double>(now - previous_time_us_) / 1e6 : 0;
  previous_time_us_ = now;

  uint64_t total = snap->system.cpu_total - previous_total_, idle = snap->system.cpu_idle - previous_idle_;
  if (previous_total_ && total) snap->cpu = 100.0 * (1 - static_cast<double>(std::min(idle, total)) / static_cast<double>(total));
  previous_total_ = snap->system.cpu_total;
  previous_idle_ = snap->system.cpu_idle;

  std::map<pid_t, Previous> seen;
  std::vector<ProcInfo> plain;
  for (pid_t pid : list_pids()) {
    auto info = read_process(pid);
    if (!info) continue;
    ProcessSample p{*info, 0, {}};
    auto before = previous_.find(pid);
    // The same pid with another start time is a different process.
    bool same = before != previous_.end() && before->second.start_ticks == p.start_ticks;
    if (same && seconds > 0)
      p.cpu = 100.0 * static_cast<double>(p.cpu_ticks - before->second.cpu_ticks) / static_cast<double>(ticks_per_second()) / seconds;
    p.command = same && !before->second.command.empty() ? before->second.command : join(read_cmdline(pid), " ").substr(0, 300);
    seen[pid] = {p.start_ticks, p.cpu_ticks, p.command};
    plain.push_back(*info);
    snap->processes.push_back(std::move(p));
  }
  previous_ = std::move(seen);

  std::map<std::string, uint64_t> service_cpu;
  for (auto& target : targets) {
    ServiceSample s;
    std::vector<pid_t> members = descendants(plain, target.pid);
    members.push_back(target.pid);
    std::set<pid_t> tree(members.begin(), members.end());
    uint64_t tree_memory = 0;
    for (auto& p : snap->processes) {
      if (!tree.contains(p.pid)) continue;
      s.cpu += p.cpu;
      tree_memory += p.memory;
      ++s.pids;
    }
    if (!target.cgroup.empty()) {
      CgroupStats stats = read_cgroup_stats(target.cgroup);
      auto before = previous_services_.find(target.name);
      if (before != previous_services_.end() && seconds > 0 && stats.cpu_us >= before->second)
        s.cpu = static_cast<double>(stats.cpu_us - before->second) / 1e4 / seconds;
      service_cpu[target.name] = stats.cpu_us;
      s.memory = stats.memory;
      if (stats.pids) s.pids = stats.pids;
    }
    if (!s.memory) s.memory = tree_memory;
    snap->services[target.name] = s;
  }
  previous_services_ = std::move(service_cpu);
  return snap;
}

}  // namespace nexus
