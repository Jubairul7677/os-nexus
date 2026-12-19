#include "daemon/optimizer.hpp"

#include <unistd.h>

#include <algorithm>
#include <cstdio>
#include <numeric>

#include "util/text.hpp"

namespace nexus {

namespace {

constexpr size_t kCpuWindow = 15;
constexpr size_t kMemoryWindow = 60;
constexpr size_t kMinMemorySamples = 30;
constexpr double kMiB = 1024.0 * 1024;

std::string percent(double value) {
  char buf[16];
  std::snprintf(buf, sizeof buf, "%.0f%%", value);
  return buf;
}

void remember(std::deque<double>& window, double value, size_t size) {
  window.push_back(value);
  if (window.size() > size) window.pop_front();
}

Json process_action(const char* command, const ProcessSample& p) {
  return Json::object({{"cmd", command}, {"pid", p.pid}, {"start", p.start_ticks}});
}

}  // namespace

Json to_json(const Advice& a) {
  return Json::object({{"id", a.id}, {"severity", a.severity}, {"title", a.title}, {"evidence", a.evidence},
                       {"advice", a.advice}, {"button", a.button}, {"action", a.action}, {"since", a.since_ms}});
}

Trend fit_line(const std::deque<double>& y) {
  // Least squares over x = 0, 1, 2, ...
  double n = static_cast<double>(y.size());
  if (n < 3) return {};
  double mean_x = (n - 1) / 2, mean_y = std::accumulate(y.begin(), y.end(), 0.0) / n;
  double xy = 0, xx = 0, yy = 0;
  for (size_t i = 0; i < y.size(); ++i) {
    double dx = static_cast<double>(i) - mean_x, dy = y[i] - mean_y;
    xy += dx * dy;
    xx += dx * dx;
    yy += dy * dy;
  }
  if (yy == 0) return {};  // flat
  return {xy / xx, xy * xy / (xx * yy)};
}

std::vector<Advice> Optimizer::observe(const Snapshot& snap, const std::vector<ServiceFacts>& services) {
  std::map<std::string, Advice> found;
  auto report = [&](Advice a) { found.emplace(a.id, std::move(a)); };
  std::map<pid_t, const ServiceFacts*> service_of;
  for (auto& s : services)
    if (s.pid > 0) service_of[s.pid] = &s;

  const SystemInfo& sys = snap.system;
  const double cpus = cpu_count();
  const double memory_used = sys.memory_total
      ? 100.0 * (1 - static_cast<double>(sys.memory_available) / static_cast<double>(sys.memory_total)) : 0;
  const bool cpu_contended = snap.cpu > 85 || sys.load1 > cpus * 1.5;

  std::map<pid_t, History> still_alive;
  std::map<pid_t, int> zombies;  // parent -> how many
  for (auto& p : snap.processes) {
    if (p.kernel_thread) continue;
    History h = history_.contains(p.pid) ? std::move(history_[p.pid]) : History{};
    if (h.start_ticks != p.start_ticks) h = History{.start_ticks = p.start_ticks, .cpu = {}, .memory = {}};
    remember(h.cpu, p.cpu, kCpuWindow);
    remember(h.memory, static_cast<double>(p.memory), kMemoryWindow);
    h.zombie_samples = p.state == 'Z' ? h.zombie_samples + 1 : 0;
    if (h.zombie_samples >= 5) ++zombies[p.ppid];
    // An isolated service runs one level below its init process.
    const ServiceFacts* service = service_of.contains(p.pid) ? service_of[p.pid]
                                  : service_of.contains(p.ppid) ? service_of[p.ppid] : nullptr;
    std::string who = (service ? service->name : p.name) + " (" + std::to_string(p.pid) + ")", key = std::to_string(p.pid);

    // Every one of the last 15 samples must be high, so a short burst is no finding.
    if (h.cpu.size() == kCpuWindow && *std::min_element(h.cpu.begin(), h.cpu.end()) > 70 && p.pid != ::getpid()) {
      double average = std::accumulate(h.cpu.begin(), h.cpu.end(), 0.0) / static_cast<double>(h.cpu.size());
      Advice a{.id = "cpu-" + key, .severity = cpu_contended ? "warning" : "info",
               .title = who + " keeps a CPU busy",
               .evidence = percent(average) + " of one CPU on average over the last " + std::to_string(kCpuWindow) + " seconds"};
      if (p.nice >= 10) {
        a.advice = "Its priority is already low, so it gives way to other programs.";
      } else {
        a.advice = cpu_contended ? "Other programs are waiting for the CPU. Lower its priority so that they go first."
                                 : "There is CPU time to spare, so this is only a problem if you did not expect it.";
        a.button = "Lower priority";
        a.action = process_action("renice", p).set("nice", 10);
      }
      report(std::move(a));
    }

    // A leak is steady growth. A program that loads its data grows in steps and then
    // stops, which fits a straight line badly.
    if (h.memory.size() >= kMinMemorySamples) {
      Trend trend = fit_line(h.memory);
      double growth = h.memory.back() - h.memory.front();
      if (trend.slope > 0 && trend.r_squared > 0.9 && growth > 10 * kMiB && growth > 0.15 * h.memory.front()) {
        Advice a{.id = "leak-" + key, .severity = "warning", .title = who + " may be leaking memory",
                 .evidence = "grew steadily from " + format_size(static_cast<uint64_t>(h.memory.front())) + " to " +
                             format_size(static_cast<uint64_t>(h.memory.back())) + " in " + std::to_string(h.memory.size()) +
                             " seconds, about " + format_size(static_cast<uint64_t>(trend.slope * 60)) + " per minute"};
        if (service) {
          a.advice = service->memory_limit ? "Restarting it frees the memory. Its limit keeps the rest of the system safe."
                                           : "Restart it to free the memory, and give it a memory limit.";
          a.button = "Restart service";
          a.action = Json::object({{"cmd", "restart"}, {"name", service->name}});
        } else {
          a.advice = "Save your work in it and restart it. Pausing it stops the growth for now.";
          a.button = "Pause";
          a.action = process_action("suspend", p);
        }
        report(std::move(a));
      }
    }
    if (memory_used > 80 && static_cast<double>(p.memory) > 0.2 * static_cast<double>(sys.memory_total))
      report({.id = "hog-" + key, .severity = "warning", .title = who + " uses a large part of the memory",
              .evidence = format_size(p.memory) + " of " + format_size(sys.memory_total) + ", while memory is " + percent(memory_used) + " full",
              .advice = "Closing it would help the most."});
    still_alive[p.pid] = std::move(h);
  }
  history_ = std::move(still_alive);

  for (auto& [parent, count] : zombies) {
    auto it = std::find_if(snap.processes.begin(), snap.processes.end(), [&](auto& p) { return p.pid == parent; });
    std::string name = it == snap.processes.end() ? "process" : it->name;
    report({.id = "zombie-" + std::to_string(parent), .severity = "info",
            .title = name + " (" + std::to_string(parent) + ") does not clean up its children",
            .evidence = std::to_string(count) + " zombie process" + (count == 1 ? "" : "es") + " waiting to be collected",
            .advice = "It should call wait(). They use no memory, only process numbers, and vanish when it ends."});
  }

  for (auto& s : services) {
    auto sample = snap.services.find(s.name);
    if (s.memory_limit && sample != snap.services.end()) {
      double used = 100.0 * static_cast<double>(sample->second.memory) / static_cast<double>(s.memory_limit);
      if (used > 90)
        report({.id = "limit-" + s.name, .severity = "warning", .title = s.name + " is close to its memory limit",
                .evidence = format_size(sample->second.memory) + " of " + format_size(s.memory_limit) + " (" + percent(used) + ")",
                .advice = "The kernel kills it when it needs more. Raise the limit if this is normal for it."});
    }
    if (s.state == "failed" || (s.state == "backoff" && s.restarts >= 2))
      report({.id = "crash-" + s.name, .severity = "error",
              .title = s.name + (s.state == "failed" ? " has failed" : " keeps crashing"),
              .evidence = (s.last_exit.empty() ? "could not start" : s.last_exit) +
                          (s.restarts ? ", after " + std::to_string(s.restarts) + (s.restarts == 1 ? " restart" : " restarts") : ""),
              .advice = "Look at the last lines of its log for the reason, then start it again.", .button = "Start again",
              .action = Json::object({{"cmd", "start"}, {"name", s.name}})});
  }

  if (memory_used > 90)
    report({.id = "system-memory", .severity = "error", .title = "Memory is almost full",
            .evidence = percent(memory_used) + " in use, " + format_size(sys.memory_available) + " left",
            .advice = "Close the largest programs before the kernel has to choose one."});
  if (sys.load1 > cpus * 2)
    report({.id = "system-cpu", .severity = "warning", .title = "The CPU is a bottleneck",
            .evidence = "on average " + std::to_string(static_cast<int>(sys.load1 + 0.5)) +
                        " tasks want to run on " + std::to_string(cpu_count()) + " CPUs",
            .advice = "Lower the priority of background work, or limit its CPU share."});
  if (uint64_t disk = sys.disk_used + sys.disk_free; disk && static_cast<double>(sys.disk_free) < 0.1 * static_cast<double>(disk))
    report({.id = "system-disk", .severity = "warning", .title = "The disk is almost full",
            .evidence = format_size(sys.disk_free) + " of " + format_size(disk) + " left",
            .advice = "Delete files you no longer need. Programs fail in strange ways when the disk is full."});

  std::vector<Advice> fresh;
  for (auto& [id, a] : found) {
    auto before = current_.find(id);
    a.since_ms = before == current_.end() ? snap.time_ms : before->second.since_ms;
    if (before == current_.end()) fresh.push_back(a);
  }
  current_ = std::move(found);
  return fresh;
}

}  // namespace nexus
