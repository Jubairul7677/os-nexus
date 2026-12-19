#include "daemon/api.hpp"

#include <dirent.h>
#include <pwd.h>
#include <signal.h>
#include <sys/resource.h>
#include <sys/utsname.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstring>
#include <sstream>
#include <stdexcept>

#include "algo/deadlock.hpp"
#include "algo/memory.hpp"
#include "algo/schedule_sim.hpp"
#include "sync/sync_lab.hpp"
#include "util/sys.hpp"

namespace nexus {

namespace {

Json failure(const std::string& why) { return Json::object({{"ok", false}, {"error", why}}); }
Json success(Json result) {
  if (!result.is_object()) result = Json(Json::Object{});
  return result.set("ok", true);
}

double round1(double v) { return std::round(v * 10) / 10; }

std::string user_name(uid_t uid) {
  static std::map<uid_t, std::string> cache;
  auto [it, is_new] = cache.try_emplace(uid);
  if (is_new) {
    passwd* pw = ::getpwuid(uid);
    it->second = pw ? pw->pw_name : std::to_string(uid);
  }
  return it->second;
}

const char* state_text(char state) {
  switch (state) {
    case 'R': return "running";
    case 'S': return "sleeping";
    case 'D': return "waiting for disk";
    case 'T': case 't': return "suspended";
    case 'Z': return "zombie";
    case 'I': return "idle";
    default: return "unknown";
  }
}

Json process_json(const ProcessSample& p) {
  return Json::object({{"pid", p.pid}, {"ppid", p.ppid}, {"name", p.name}, {"state", state_text(p.state)},
                       {"user", user_name(p.uid)}, {"threads", p.threads}, {"nice", p.nice}, {"cpu", round1(p.cpu)},
                       {"memory", p.memory}, {"time", static_cast<double>(p.cpu_ticks) / static_cast<double>(ticks_per_second())},
                       {"start", p.start_ticks}, {"kernel", p.kernel_thread}, {"command", p.command}});
}

// A process chosen by the user a moment ago. By now its pid may belong to a different
// process, so it counts as the same one only if the start time matches too. Opening
// the pidfd first and checking second leaves no gap in between.
UniqueFd open_process(const Json& request) {
  pid_t pid = static_cast<pid_t>(request["pid"].integer());
  if (pid <= 1 || pid == ::getpid()) throw std::runtime_error("that process must not be touched");
  UniqueFd fd(pidfd_open(pid));
  auto info = read_process(pid);
  if (!fd || !info) throw std::runtime_error("process " + std::to_string(pid) + " no longer exists");
  if (info->kernel_thread) throw std::runtime_error("that is part of the kernel");
  if (!request["start"].is_null() && static_cast<uint64_t>(request["start"].integer()) != info->start_ticks)
    throw std::runtime_error("process " + std::to_string(pid) + " has ended, and its number now belongs to another one");
  return fd;
}

}  // namespace

Api::Api(EventLoop& loop, Supervisor& supervisor, Journal& journal, const CgroupRoot& cgroups, LogWriter& log, Actions actions)
    : loop_(loop), supervisor_(supervisor), journal_(journal), cgroups_(cgroups), log_(log), actions_(std::move(actions)),
      lab_thread_([this] {
        while (auto job = lab_queue_.pop()) (*job)();
      }),
      sampler_([this] { loop_.post([this] { on_sample(); }); }) {
  register_commands();
  if (::access((log_.directory() + "/history.csv").c_str(), F_OK) != 0) log_.write("history.csv", "time,cpu_percent,memory_mb,processes");
  journal_.subscribe([this](const Event& event) { broadcast("event", to_json(event)); });
  supervisor_.set_output_listener([this](const std::string& service, const LogLine& line) {
    broadcast("output", Json::object({{"service", service}, {"time", line.time_ms}, {"text", line.text}}));
  });
}

Api::~Api() {
  lab_queue_.close();
  lab_thread_.join();
}

void Api::broadcast(const std::string& type, const Json& message) {
  for (auto& listener : listeners_) listener(type, message);
}

void Api::handle(const Json& request, const Caller& caller, Reply reply) {
  auto it = commands_.find(request["cmd"].str());
  if (it == commands_.end()) return reply(failure("unknown command '" + request["cmd"].str() + "'"));
  if (it->second.changes_something && !caller.may_control)
    return reply(failure("permission denied: only root or the user who started nexusd may do that (try sudo)"));
  try {
    it->second.run(request, reply);
  } catch (const std::exception& e) {
    reply(failure(e.what()));
  }
}

void Api::simple(const std::string& name, bool changes, std::function<Json(const Json&)> run) {
  commands_[name] = {changes, [run = std::move(run)](const Json& r, const Reply& reply) { reply(success(run(r))); }};
}

// Runs a blocking function on the lab thread and brings its result back to the loop.
void Api::in_lab(const std::string& name, Json (*run)(const Json&)) {
  commands_[name] = {true, [this, run](const Json& r, const Reply& reply) {
    bool queued = lab_queue_.try_push([this, run, r, reply] {
      Json result;
      try {
        result = success(run(r));
      } catch (const std::exception& e) {
        result = failure(e.what());
      }
      loop_.post([reply, result = std::move(result)] { reply(result); });
    });
    if (!queued) reply(failure("several demos are already waiting, try again in a moment"));
  }};
}

void Api::register_commands() {
  auto name = [](const Json& r) { return r["name"].str(); };

  simple("status", false, [this](auto&) { return status(); });
  simple("ps", false, [this](auto&) { return process_list(); });
  simple("process", false, [this](auto& r) { return process_details(static_cast<pid_t>(r["pid"].integer())); });
  simple("tree", false, [this, name](auto& r) { return service_tree(name(r)); });
  simple("history", false, [this](auto&) {
    return Json::object({{"moments", Json(Json::Array(history_.begin(), history_.end()))}});
  });
  simple("events", false, [this](auto& r) {
    return Json::object({{"events", journal_.recent(static_cast<size_t>(std::clamp<int64_t>(r["count"].integer(100), 1, 500)))}});
  });
  // Output can contain secrets, so reading it needs the same rights as control.
  simple("logs", true, [this, name](auto& r) {
    return Json::object({{"lines", supervisor_.log_lines(name(r), static_cast<size_t>(std::clamp<int64_t>(r["count"].integer(100), 1, 500)))}});
  });

  simple("start", true, [this, name](auto& r) { return supervisor_.start(name(r)), Json(); });
  simple("stop", true, [this, name](auto& r) { return supervisor_.stop(name(r)), Json(); });
  simple("restart", true, [this, name](auto& r) { return supervisor_.restart(name(r)), Json(); });
  simple("pause", true, [this, name](auto& r) { return supervisor_.pause(name(r)), Json(); });
  simple("resume", true, [this, name](auto& r) { return supervisor_.resume(name(r)), Json(); });
  simple("remove", true, [this, name](auto& r) { return supervisor_.remove(name(r)), Json(); });
  simple("run", true, [this](auto& r) { return supervisor_.add(service_from_json(r)), Json(); });
  simple("attach", true, [this, name](auto& r) {
    bool restart = r["restart"].boolean();
    supervisor_.attach(name(r), static_cast<pid_t>(r["pid"].integer()), restart ? RestartPolicy::Always : RestartPolicy::Never);
    return Json();
  });
  simple("reload", true, [this](auto&) { return actions_.reload(), Json(); });
  simple("shutdown", true, [this](auto&) { return actions_.shut_down(), Json(); });

  simple("terminate", true, [this](auto& r) { return signal_process(r, SIGTERM, "asked to end"), Json(); });
  simple("kill", true, [this](auto& r) { return signal_process(r, SIGKILL, "killed"), Json(); });
  simple("suspend", true, [this](auto& r) { return signal_process(r, SIGSTOP, "suspended"), Json(); });
  simple("continue", true, [this](auto& r) { return signal_process(r, SIGCONT, "continued"), Json(); });
  simple("renice", true, [this](auto& r) { return renice(r), Json(); });

  simple("schedule", false, [](auto& r) {
    return to_json(simulate(r["policy"].str(), options_from_json(r), tasks_from_json(r)));
  });
  commands_["schedule_real"] = {true, [this](const Json& r, const Reply& reply) { run_for_real(r, reply); }};
  simple("arena", false, [](auto& r) { return run_arena(r); });
  simple("paging", false, [](auto& r) { return run_paging(r); });
  simple("translate", false, [](auto& r) { return translate_address(r); });
  simple("banker", false, [](auto& r) { return run_banker(r); });
  simple("detect", false, [](auto& r) { return run_detection(r); });
  in_lab("race", race_demo);
  in_lab("producer_consumer", producer_consumer_demo);
  in_lab("readers_writers", readers_writers_demo);
  in_lab("philosophers", philosophers_demo);
}

// ---------------------------------------------------------------- measurements

void Api::on_sample() {
  auto snap = sampler_.latest();
  std::vector<Optimizer::ServiceFacts> facts;
  std::vector<Sampler::Target> targets;
  for (auto& [name, s] : supervisor_.services()) {
    facts.push_back({name, to_string(s.state), s.pid, s.restarts, s.last_exit, s.config.limits.memory});
    if (has_process(s.state)) targets.push_back({name, s.pid, s.cgroup && !s.attached ? s.cgroup->path() : ""});
  }
  sampler_.set_targets(std::move(targets));
  for (auto& a : optimizer_.observe(*snap, facts))
    journal_.add(a.severity == "info" ? Level::Info : Level::Warning, "optimizer", a.title + ": " + a.evidence);
  if (samples_++ % 5 == 0) {
    std::ostringstream row;
    row << format_time(snap->time_ms, true) << "," << round1(snap->cpu) << ","
        << (snap->system.memory_total - snap->system.memory_available) / 1048576 << "," << snap->processes.size();
    log_.write("history.csv", row.str());
  }
  history_.push_back(moment(*snap));
  if (history_.size() > 120) history_.pop_front();
  broadcast("live", status().set("moment", history_.back()));
}

// One second of the overview chart: the totals and the processes that used the CPU.
Json Api::moment(const Snapshot& snap) const {
  std::vector<const ProcessSample*> busy;
  for (auto& p : snap.processes)
    if (p.cpu >= 0.5) busy.push_back(&p);
  std::sort(busy.begin(), busy.end(), [](auto* a, auto* b) { return a->cpu > b->cpu; });
  if (busy.size() > 12) busy.resize(12);
  // The service's name says more than the program's. Isolated services run one level
  // below their init process.
  auto label = [&](const ProcessSample& p) {
    for (auto& [name, s] : supervisor_.services())
      if (s.pid > 0 && (s.pid == p.pid || (s.has_init && s.pid == p.ppid))) return name;
    return p.name;
  };
  Json top = Json::array();
  for (auto* p : busy) top.push(Json::object({{"pid", p->pid}, {"name", label(*p)}, {"cpu", round1(p->cpu)}}));
  double total = static_cast<double>(std::max<uint64_t>(snap.system.memory_total, 1));
  return Json::object({{"time", snap.time_ms}, {"cpu", round1(snap.cpu)},
                       {"memory", round1(100 * (1 - static_cast<double>(snap.system.memory_available) / total))}, {"top", top}});
}

Json Api::status() const {
  auto snap = sampler_.latest();
  const SystemInfo& s = snap->system;
  utsname host{};
  ::uname(&host);
  size_t shown = static_cast<size_t>(std::count_if(snap->processes.begin(), snap->processes.end(), [](auto& p) { return !p.kernel_thread; }));
  int threads = 0;
  for (auto& p : snap->processes) threads += p.threads;
  return Json::object({
      {"time", snap->time_ms},
      {"system", Json::object({{"host", host.nodename}, {"kernel", host.release}, {"cpus", cpu_count()}, {"cpu", round1(snap->cpu)},
                               {"memory_total", s.memory_total}, {"memory_used", s.memory_total - s.memory_available},
                               {"swap_total", s.swap_total}, {"swap_used", s.swap_total - s.swap_free},
                               {"disk_used", s.disk_used}, {"disk_free", s.disk_free}, {"load", s.load1},
                               {"pressure_cpu", s.pressure_cpu}, {"pressure_memory", s.pressure_memory}, {"uptime", s.uptime},
                               {"processes", shown}, {"kernel_threads", snap->processes.size() - shown}, {"threads", threads},
                               {"root", ::geteuid() == 0}, {"limits_note", cgroups_.note()}})},
      {"services", service_list()},
      {"advice", advice()},
  });
}

Json Api::service_list() const {
  auto snap = sampler_.latest();
  Json out = Json::array();
  for (auto& [name, s] : supervisor_.services()) {
    Json item = supervisor_.info(s);
    auto it = snap->services.find(name);
    ServiceSample sample = it != snap->services.end() && has_process(s.state) ? it->second : ServiceSample{};
    item.set("cpu", round1(sample.cpu)).set("memory", sample.memory).set("pids", sample.pids);
    out.push(std::move(item));
  }
  return out;
}

Json Api::process_list() const {
  Json out = Json::array();
  for (auto& p : sampler_.latest()->processes) out.push(process_json(p));
  return Json::object({{"processes", out}});
}

Json Api::process_details(pid_t pid) const {
  auto snap = sampler_.latest();
  auto it = std::find_if(snap->processes.begin(), snap->processes.end(), [&](auto& p) { return p.pid == pid; });
  if (it == snap->processes.end()) throw std::runtime_error("process " + std::to_string(pid) + " no longer exists");
  Json out = process_json(*it);
  out.set("minor_faults", it->minor_faults).set("major_faults", it->major_faults);
  out.set("started", wall_ms() - static_cast<int64_t>((snap->system.uptime - static_cast<double>(it->start_ticks) /
                                                       static_cast<double>(ticks_per_second())) * 1000));
  // The rest of the process control block, as far as the kernel shows it to us.
  if (auto text = read_file("/proc/" + std::to_string(pid) + "/status")) {
    std::istringstream in(*text);
    for (std::string line; std::getline(in, line);) {
      size_t colon = line.find(':');
      if (colon == std::string::npos) continue;
      std::string key = line.substr(0, colon), value(trim(std::string_view(line).substr(colon + 1)));
      if (key == "voluntary_ctxt_switches") out.set("voluntary_switches", std::atof(value.c_str()));
      else if (key == "nonvoluntary_ctxt_switches") out.set("forced_switches", std::atof(value.c_str()));
      else if (key == "VmSize") out.set("virtual", std::atof(value.c_str()) * 1024);
      else if (key == "VmHWM") out.set("peak", std::atof(value.c_str()) * 1024);
      else if (key == "VmStk") out.set("stack", std::atof(value.c_str()) * 1024);
      else if (key == "VmData") out.set("data", std::atof(value.c_str()) * 1024);
    }
  }
  if (DIR* dir = ::opendir(("/proc/" + std::to_string(pid) + "/fd").c_str())) {
    int count = -2;  // "." and ".."
    while (::readdir(dir)) ++count;
    ::closedir(dir);
    out.set("open_files", count);
    out.set("directory", read_cwd(pid));
  }
  return out;
}

Json Api::service_tree(const std::string& name) const {
  auto it = supervisor_.services().find(name);
  if (it == supervisor_.services().end()) throw std::runtime_error("there is no service called '" + name + "'");
  Json out = Json::array();
  std::vector<pid_t> members = supervisor_.members(it->second);
  std::sort(members.begin(), members.end());
  for (pid_t pid : members)
    if (auto p = read_process(pid))
      out.push(Json::object({{"pid", p->pid}, {"ppid", p->ppid}, {"name", p->name}, {"state", state_text(p->state)},
                             {"memory", p->memory}, {"command", join(read_cmdline(p->pid), " ")}}));
  return Json::object({{"processes", out}});
}

Json Api::advice() const {
  Json out = Json::array();
  for (const char* severity : {"error", "warning", "info"})
    for (auto& [id, a] : optimizer_.current())
      if (a.severity == severity) out.push(to_json(a));
  return out;
}

// ------------------------------------------------------- acting on any process

void Api::signal_process(const Json& request, int signal, const char* verb) {
  UniqueFd process = open_process(request);
  auto info = read_process(static_cast<pid_t>(request["pid"].integer()));
  if (pidfd_send_signal(process.get(), signal) != 0)
    throw std::runtime_error(errno == EPERM ? "not allowed: that process belongs to another user" : std::strerror(errno));
  journal_.add(Level::Info, "processes", (info ? info->name : "process") + " (" + std::to_string(request["pid"].integer()) + ") " + verb);
}

void Api::renice(const Json& request) {
  UniqueFd process = open_process(request);
  int nice = static_cast<int>(std::clamp<int64_t>(request["nice"].integer(), -20, 19));
  pid_t pid = static_cast<pid_t>(request["pid"].integer());
  // On Linux, priority belongs to each thread, not to the process as a whole.
  if (DIR* dir = ::opendir(("/proc/" + std::to_string(pid) + "/task").c_str())) {
    int error = 0;
    while (dirent* entry = ::readdir(dir)) {
      id_t thread = static_cast<id_t>(std::atoi(entry->d_name));
      if (thread > 0 && ::setpriority(PRIO_PROCESS, thread, nice) != 0 && errno != ESRCH) error = errno;
    }
    ::closedir(dir);
    if (error)
      throw std::runtime_error(error == EACCES ? "only root may raise a priority" : std::string("not allowed: ") + std::strerror(error));
  }
  journal_.add(Level::Info, "processes", "priority of process " + std::to_string(pid) + " set to nice " + std::to_string(nice));
}

// ------------------------------------------------------------- real scheduling

void Api::run_for_real(const Json& request, const Reply& reply) {
  if (real_run_) throw std::runtime_error("another run is still in progress");
  double scale = request["scale"].num(10);
  if (!(scale >= 1 && scale <= 1000)) throw std::runtime_error("the stretch factor must be from 1 to 1000");
  auto specs = tasks_from_json(request, scale);
  Us total = 0;
  for (auto& s : specs) total += s.burst + s.io_total();
  Us last_arrival = std::max_element(specs.begin(), specs.end(), [](auto& a, auto& b) { return a.arrival < b.arrival; })->arrival;
  if (total + last_arrival > 30'000'000)
    throw std::runtime_error("that would take more than 30 seconds: use a smaller stretch factor");
  std::string policy = request["policy"].str();
  real_run_ = std::make_unique<RealRun>(loop_, policy, options_from_json(request, scale), specs,
                                        [this, reply, scale](const RunResult& result) {
    real_run_.reset();
    reply(success(to_json(result, scale)));
  });
}

bool Api::on_child_exit(pid_t pid) { return real_run_ && real_run_->on_child_exit(pid); }

}  // namespace nexus
