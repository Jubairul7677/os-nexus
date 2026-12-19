#include "daemon/supervisor.hpp"

#include <pwd.h>
#include <signal.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <stdexcept>

#include "proc/depgraph.hpp"
#include "proc/procfs.hpp"
#include "proc/spawn.hpp"
#include "util/sys.hpp"

namespace nexus {

namespace {

constexpr size_t kLogLinesKept = 500;
constexpr size_t kMaxLineLength = 4096;

// Services get a small, predictable environment instead of whatever the daemon's
// shell happened to have set.
std::vector<std::string> build_environment(const ServiceConfig& c) {
  // Our own directory comes last, so that nexus-demo is found without a path.
  static const std::string own_directory = std::filesystem::read_symlink("/proc/self/exe").parent_path();
  std::vector<std::string> env{"PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin:" + own_directory,
                               "LANG=C.UTF-8", "NEXUS_SERVICE=" + c.name};
  passwd* pw = c.user.empty() ? ::getpwuid(::geteuid()) : ::getpwnam(c.user.c_str());
  if (pw) {
    env.push_back(std::string("HOME=") + pw->pw_dir);
    env.push_back(std::string("USER=") + pw->pw_name);
  }
  if (const char* zone = std::getenv("TZ")) env.push_back(std::string("TZ=") + zone);
  if (c.ready == ReadyWhen::Signalled) env.push_back("NEXUS_READY_FD=3");
  for (auto& setting : c.env) {  // a service's own settings replace ours
    std::string key = setting.substr(0, setting.find('=') + 1);
    std::erase_if(env, [&](const std::string& e) { return e.starts_with(key); });
    env.push_back(setting);
  }
  return env;
}

bool needs(const Service& s, const std::string& name) {
  return std::find(s.config.needs.begin(), s.config.needs.end(), name) != s.config.needs.end();
}

}  // namespace

Supervisor::Supervisor(EventLoop& loop, LogWriter& log, Journal& journal, const CgroupRoot& cgroups,
                       std::string default_user)
    : loop_(loop), log_(log), journal_(journal), cgroups_(cgroups), default_user_(std::move(default_user)) {}

Supervisor::~Supervisor() = default;

Service& Supervisor::find(const std::string& name) {
  auto it = services_.find(name);
  if (it == services_.end()) throw std::runtime_error("there is no service called '" + name + "'");
  return it->second;
}

// ---------------------------------------------------------------- configuration

void Supervisor::check_dependencies(const ServiceConfig* extra) const {
  DependencyGraph graph;
  auto add_node = [&](const ServiceConfig& c) {
    auto& deps = graph[c.name];
    deps = c.needs;
    deps.insert(deps.end(), c.after.begin(), c.after.end());
  };
  for (auto& [name, s] : services_) add_node(s.next_config ? *s.next_config : s.config);
  if (extra) add_node(*extra);
  start_order(graph);  // throws on a cycle or an unknown name
}

void Supervisor::load(const std::map<std::string, ServiceConfig>& configs) {
  // Check the new set as a whole before changing anything.
  DependencyGraph graph;
  for (auto& [name, c] : configs) {
    graph[name] = c.needs;
    graph[name].insert(graph[name].end(), c.after.begin(), c.after.end());
  }
  for (auto& [name, s] : services_)
    if (!s.from_file) graph.try_emplace(name);
  start_order(graph);

  for (auto it = services_.begin(); it != services_.end();) {
    Service& s = it->second;
    if (s.from_file && !configs.contains(it->first)) {
      if (has_process(s.state)) {
        s.from_file = false;  // keep it listed until it is gone
        s.wanted = false;
        journal_.add(Level::Info, it->first, "its file was removed, stopping it");
      } else {
        it = forget(it);
        continue;
      }
    }
    ++it;
  }
  for (auto& [name, config] : configs) {
    auto [it, is_new] = services_.try_emplace(name);
    Service& s = it->second;
    ServiceConfig c = config;
    if (c.user.empty()) c.user = default_user_;
    s.from_file = true;
    if (is_new) {
      s.config = std::move(c);
      s.wanted = s.config.autostart;
    } else if (s.config != c) {
      if (has_process(s.state)) {
        s.next_config = std::move(c);
        journal_.add(Level::Info, name, "its file changed; restart it to apply the new settings");
      } else {
        s.config = std::move(c);
        s.cgroup.reset();  // limits are applied again at the next start
      }
    }
  }
  reconcile();
}

void Supervisor::add(const ServiceConfig& config) {
  auto it = services_.find(config.name);
  if (it != services_.end()) {
    if (it->second.from_file || has_process(it->second.state) || it->second.state == State::Backoff)
      throw std::runtime_error("a service called '" + config.name + "' already exists");
    forget(it);  // replaces a finished one of the same name
  }
  check_dependencies(&config);
  Service& s = services_[config.name];
  s.config = config;
  if (s.config.user.empty()) s.config.user = default_user_;
  s.wanted = true;
  reconcile();
}

void Supervisor::attach(const std::string& name, pid_t pid, RestartPolicy policy) {
  if (!valid_name(name)) throw std::runtime_error("bad service name '" + name + "'");
  if (services_.contains(name)) throw std::runtime_error("a service called '" + name + "' already exists");
  if (pid <= 1 || pid == ::getpid() || manages(pid)) throw std::runtime_error("that process cannot be attached");
  // A pidfd becomes readable when the process ends, so even a process that is not our
  // child can be waited for without polling. It also pins this exact process: the pid
  // may be reused later, the pidfd never refers to anything else.
  UniqueFd pidfd(pidfd_open(pid));
  if (!pidfd) throw std::runtime_error("cannot attach to " + std::to_string(pid) + ": " + std::strerror(errno));
  if (pidfd_send_signal(pidfd.get(), 0) != 0)
    throw std::runtime_error("not allowed to control process " + std::to_string(pid));
  auto info = read_process(pid);
  std::vector<std::string> command = read_cmdline(pid);
  if (!info || command.empty()) throw std::runtime_error("cannot read the command line of process " + std::to_string(pid));

  Service& s = services_[name];
  s.config.name = name;
  s.config.command = command;
  s.config.directory = read_cwd(pid);
  s.config.env = read_environ(pid);
  std::erase_if(s.config.env, [](const std::string& e) { return e.find('=') == std::string::npos; });
  if (passwd* pw = ::getpwuid(info->uid); pw && info->uid != ::geteuid()) s.config.user = pw->pw_name;
  s.config.restart.policy = policy;
  s.wanted = true;
  s.attached = true;
  s.pid = pid;
  s.pidfd = std::move(pidfd);
  s.started_ms = wall_ms() - static_cast<int64_t>(read_system().uptime * 1000) +
                 static_cast<int64_t>(info->start_ticks) * 1000 / ticks_per_second();
  loop_.watch(s.pidfd.get(), EPOLLIN, [this, &s](uint32_t) { finished(s, ExitStatus{0, 0, false}); });
  set_state(s, State::Running, Level::Good, "attached to process " + std::to_string(pid));
}

// -------------------------------------------------------------------- requests

void Supervisor::start(const std::string& name) {
  // Also start, recursively, everything this service needs.
  Service& s = find(name);
  for (auto& dep : s.config.needs)
    if (!satisfies_dependents(find(dep).state)) start(dep);
  s.wanted = true;
  if (s.state == State::Backoff || s.state == State::Finished || s.state == State::Failed) {
    s.failures.clear();
    clear_timer(s);
    set_state(s, State::Stopped, Level::Info, "start requested");
  }
  if (s.state == State::Stopping) s.restart_requested = true;
  reconcile();
}

void Supervisor::stop(const std::string& name) {
  Service& s = find(name);
  s.restart_requested = false;
  if (s.state == State::Stopped && !s.wanted) throw std::runtime_error("'" + name + "' is not running");
  s.wanted = false;
  // Whatever needs this service cannot keep running without it.
  for (auto& [other, o] : services_)
    if (o.wanted && needs(o, name)) stop(other);
  reconcile();
}

void Supervisor::restart(const std::string& name) {
  Service& s = find(name);
  if (!has_process(s.state)) return start(name);
  s.wanted = true;
  s.restart_requested = true;
  s.failures.clear();
  if (s.state != State::Stopping) begin_stop(s);
}

void Supervisor::pause(const std::string& name) {
  Service& s = find(name);
  if (s.state != State::Running) throw std::runtime_error("'" + name + "' is not running");
  bool ok = s.cgroup ? s.cgroup->freeze(true)
                     : (s.attached ? pidfd_send_signal(s.pidfd.get(), SIGSTOP) : ::kill(-s.pid, SIGSTOP)) == 0;
  if (!ok) throw std::runtime_error("could not pause '" + name + "': " + std::strerror(errno));
  set_state(s, State::Paused, Level::Info, "paused");
}

void Supervisor::resume(const std::string& name) {
  Service& s = find(name);
  if (s.state != State::Paused) throw std::runtime_error("'" + name + "' is not paused");
  if (s.cgroup) s.cgroup->freeze(false);
  else if (s.attached) pidfd_send_signal(s.pidfd.get(), SIGCONT);
  else ::kill(-s.pid, SIGCONT);
  set_state(s, State::Running, Level::Good, "resumed");
}

void Supervisor::remove(const std::string& name) {
  Service& s = find(name);
  if (s.from_file) throw std::runtime_error("'" + name + "' comes from a file: delete the file and run 'nexus reload'");
  if (has_process(s.state)) throw std::runtime_error("stop '" + name + "' first");
  for (auto& [other, o] : services_) {
    const auto& after = o.config.after;
    if (needs(o, name) || std::find(after.begin(), after.end(), name) != after.end())
      throw std::runtime_error("the settings of '" + other + "' refer to it");
  }
  forget(services_.find(name));
}

std::map<std::string, Service>::iterator Supervisor::forget(std::map<std::string, Service>::iterator it) {
  Service& s = it->second;
  clear_timer(s);
  for (UniqueFd* fd : {&s.output, &s.exec_status, &s.ready, &s.pidfd}) close_fd(*fd);  // handlers refer to `s`
  return services_.erase(it);
}

bool Supervisor::manages(pid_t pid) const {
  return std::any_of(services_.begin(), services_.end(), [&](auto& entry) { return entry.second.pid == pid; });
}

void Supervisor::shut_down(std::function<void()> done) {
  bool impatient = static_cast<bool>(on_shut_down_);
  on_shut_down_ = std::move(done);
  for (auto& [name, s] : services_) {
    s.wanted = false;
    s.restart_requested = false;
    if (impatient && has_process(s.state)) kill_everything(s);
  }
  reconcile();
}

// --------------------------------------------------------------- state machine

void Supervisor::reconcile() {
  // A step can itself cause another reconcile() (a failed launch, for example).
  // Remember that and go round again instead of recursing.
  if (reconciling_) {
    again_ = true;
    return;
  }
  reconciling_ = true;
  // Must be undone even if a step throws: a flag left behind would switch off the
  // supervisor for good.
  struct Reset {
    bool& flag;
    ~Reset() { flag = false; }
  };
  {
    Reset reset{reconciling_};
    do {
      again_ = false;
      for (auto& [name, s] : services_)
        if (step(s)) again_ = true;
    } while (again_);
  }

  if (on_shut_down_ && std::none_of(services_.begin(), services_.end(), [](auto& e) { return has_process(e.second.state); }))
    loop_.post(std::exchange(on_shut_down_, [] {}));
}

// Moves one service one step towards what is wanted. Returns true if it did something.
bool Supervisor::step(Service& s) {
  if (s.wanted && (s.state == State::Stopped || s.state == State::Waiting)) {
    std::string waiting_for;
    for (auto& dep : s.config.needs) {
      State state = services_.at(dep).state;
      if (state == State::Failed) {
        s.wanted = false;
        set_state(s, State::Failed, Level::Error, "cannot start: it needs '" + dep + "', which failed");
        return true;
      }
      if (!satisfies_dependents(state)) waiting_for = dep;
    }
    for (auto& dep : s.config.after) {
      const Service& d = services_.at(dep);
      if (d.wanted && !satisfies_dependents(d.state)) waiting_for = dep;
    }
    if (!waiting_for.empty()) {
      if (s.state == State::Waiting) return false;
      set_state(s, State::Waiting, Level::Info, "waiting for '" + waiting_for + "'");
      return true;
    }
    launch(s);
    return true;
  }
  if (!s.wanted && (s.state == State::Waiting || s.state == State::Backoff)) {
    clear_timer(s);
    set_state(s, State::Stopped, Level::Info, "stopped");
    return true;
  }
  if (!s.wanted && has_process(s.state) && s.state != State::Stopping) {
    // Stop in reverse order: wait until nothing that needs us is left.
    for (auto& [other, o] : services_)
      if (has_process(o.state) && needs(o, s.config.name)) return false;
    begin_stop(s);
    return true;
  }
  return false;
}

void Supervisor::launch(Service& s) {
  if (s.next_config) {
    s.config = std::move(*s.next_config);
    s.next_config.reset();
    s.cgroup.reset();
  }
  const std::string& name = s.config.name;
  if (!s.cgroup && (s.cgroup = cgroups_.create(name))) {
    for (auto& problem : s.cgroup->apply(s.config.limits)) journal_.add(Level::Warning, name, problem);
  } else if (!s.cgroup && s.config.limits != Limits{}) {
    journal_.add(Level::Warning, name, "limits not enforced: " + cgroups_.note());
  }
  s.oom_kills_before = s.cgroup ? s.cgroup->oom_kills() : 0;
  if (s.cgroup) s.cgroup->freeze(false);

  SpawnRequest request;
  request.command = s.config.command;
  request.env = build_environment(s.config);
  request.directory = s.config.directory;
  request.user = s.config.user;
  request.nice = s.config.nice;
  request.max_files = s.config.limits.files;
  request.isolation = s.config.isolation;
  Pipe output, ready;

  s.exec_error.clear();
  try {
    output = make_pipe();
    request.output_fd = output.write_end.get();
    if (s.config.ready == ReadyWhen::Signalled) {
      ready = make_pipe();
      request.ready_fd = ready.write_end.get();
    }
    Spawned child = spawn(request, [&](pid_t pid) {
      if (s.cgroup && !s.cgroup->add(pid)) throw_errno("add to cgroup");
    });
    s.pid = child.pid;
    s.pidfd = std::move(child.pidfd);
    s.exec_status = std::move(child.exec_status);
    s.has_init = child.has_init;
  } catch (const std::exception& e) {
    s.wanted = false;
    s.last_exit = std::string("could not start: ") + e.what();
    set_state(s, State::Failed, Level::Error, s.last_exit);
    return;
  }
  s.attached = false;
  s.started_ms = wall_ms();

  close_fd(s.output);  // an orphan of the previous run may have kept the old pipe open
  s.output = std::move(output.read_end);
  set_nonblocking(s.output.get());
  loop_.watch(s.output.get(), EPOLLIN, [this, &s](uint32_t) { read_output(s); });
  loop_.watch(s.exec_status.get(), EPOLLIN, [this, &s](uint32_t) { check_exec(s); });
  if (ready.read_end) {
    s.ready = std::move(ready.read_end);
    set_nonblocking(s.ready.get());
    loop_.watch(s.ready.get(), EPOLLIN, [this, &s](uint32_t) {
      char buf[64];
      ssize_t n = ::read(s.ready.get(), buf, sizeof buf);
      close_fd(s.ready);
      if (n > 0) became_ready(s);
      else journal_.add(Level::Warning, s.config.name, "closed its readiness pipe without reporting ready");
    });
    set_timer(s, s.config.ready_timeout, [this](Service& late) {
      journal_.add(Level::Error, late.config.name, "not ready in time, killing it");
      kill_everything(late);
    });
  }
  set_state(s, State::Starting, Level::Info, "starting as process " + std::to_string(s.pid));
}

void Supervisor::check_exec(Service& s) {
  if (!s.exec_status) return;
  ExecError error{};
  ssize_t n = ::read(s.exec_status.get(), &error, sizeof error);
  if (n < 0) return;  // EAGAIN: still being set up
  close_fd(s.exec_status);
  if (n == sizeof error) {
    s.exec_error = describe(error);  // the exit that follows will report it
  } else if (s.config.ready == ReadyWhen::Started) {
    became_ready(s);  // the pipe was closed by a successful exec
  }
}

void Supervisor::became_ready(Service& s) {
  if (s.state != State::Starting) return;
  clear_timer(s);
  set_state(s, State::Running, Level::Good, "running");
  reconcile();  // others may have been waiting for this one
}

void Supervisor::begin_stop(Service& s) {
  set_state(s, State::Stopping, Level::Info, "asked to stop with " + signal_name(s.config.stop_signal));
  pidfd_send_signal(s.pidfd.get(), s.config.stop_signal);
  // A paused process would only see the signal once it runs again.
  if (s.cgroup) s.cgroup->freeze(false);
  else if (s.attached) pidfd_send_signal(s.pidfd.get(), SIGCONT);
  else ::kill(-s.pid, SIGCONT);
  set_timer(s, s.config.stop_timeout, [this](Service& late) {
    journal_.add(Level::Warning, late.config.name,
                 "did not stop within " + format_duration(late.config.stop_timeout) + ", killing it");
    kill_everything(late);
  });
}

// Ends the service and everything it ever started.
void Supervisor::kill_everything(Service& s) {
  if (s.pid <= 1) return;  // kill(-pid) with pid -1 would hit process 1
  if (s.attached) {
    pidfd_send_signal(s.pidfd.get(), SIGKILL);
    return;
  }
  if (s.cgroup && s.cgroup->kill_all()) return;  // nothing can escape from a cgroup
  // Without one, the process group is the first guess, but a program can leave it by
  // calling setsid(). So look for the others one by one.
  std::vector<pid_t> all = members(s);
  ::kill(-s.pid, SIGKILL);
  for (pid_t pid : all) ::kill(pid, SIGKILL);
}

std::vector<pid_t> Supervisor::members(const Service& s) const {
  if (!has_process(s.state) || s.pid <= 0) return {};
  if (s.cgroup && !s.attached) return s.cgroup->members();
  std::vector<ProcInfo> all;
  for (pid_t pid : list_pids())
    if (auto p = read_process(pid)) all.push_back(*p);
  std::vector<pid_t> roots{s.pid};
  // A process whose parent has ended is adopted by us (see PR_SET_CHILD_SUBREAPER).
  // Which service it came from is still written in the environment it inherited.
  const std::string mark = "NEXUS_SERVICE=" + s.config.name;
  for (auto& p : all) {
    if (p.ppid != ::getpid() || p.state == 'Z' || manages(p.pid)) continue;
    auto env = read_environ(p.pid);
    if (std::find(env.begin(), env.end(), mark) != env.end()) roots.push_back(p.pid);
  }
  std::vector<pid_t> out = roots;
  for (pid_t root : roots)
    for (pid_t pid : descendants(all, root)) out.push_back(pid);
  return out;
}

bool Supervisor::on_child_exit(pid_t pid, ExitStatus status) {
  for (auto& [name, s] : services_) {
    if (s.pid != pid || s.attached) continue;
    // run_init() reports a signal the way a shell does, as 128 + its number. There are 64.
    if (s.has_init && status.code > 128 && status.code <= 128 + 64) status = {0, status.code - 128, true};
    finished(s, status);
    return true;
  }
  return false;
}

void Supervisor::finished(Service& s, ExitStatus status) {
  check_exec(s);
  if (s.output) read_output(s);  // last words, such as an error message
  if (!s.partial_line.empty()) add_log_line(s, std::exchange(s.partial_line, {}));
  // The main process has ended, but is not reaped yet, so its pid cannot have been
  // reused and it is still safe to address its group.
  if (!s.attached) kill_everything(s);

  clear_timer(s);
  close_fd(s.exec_status);
  close_fd(s.ready);
  close_fd(s.pidfd);
  s.pid = -1;

  bool out_of_memory = s.cgroup && s.cgroup->oom_kills() > s.oom_kills_before;
  std::string why = !s.exec_error.empty() ? s.exec_error
                    : out_of_memory ? "killed by the kernel: went over its memory limit of " + format_size(s.config.limits.memory)
                    : !status.known ? "ended (attached, so the exit code is unknown)"
                    : status.signal ? "killed by " + signal_name(status.signal)
                                    : "exited with code " + std::to_string(status.code);
  s.last_exit = why;

  if (s.state == State::Stopping) {
    set_state(s, State::Stopped, Level::Info, "stopped (" + why + ")");
    if (std::exchange(s.restart_requested, false)) {
      s.wanted = true;
      ++s.restarts;
    }
  } else if (!s.exec_error.empty()) {
    s.wanted = false;  // trying again would not help
    set_state(s, State::Failed, Level::Error, why);
  } else {
    bool success = status.success();
    RestartPolicy policy = s.config.restart.policy;
    if (policy == RestartPolicy::Never || (policy == RestartPolicy::OnFailure && success)) {
      s.wanted = false;
      if (!status.known) success = true;  // no evidence of a crash
      set_state(s, success ? State::Finished : State::Failed, success ? Level::Good : Level::Error, why);
    } else {
      auto now = EventLoop::Clock::now();
      s.failures.push_back(now);
      while (now - s.failures.front() > s.config.restart.window) s.failures.pop_front();
      int count = static_cast<int>(s.failures.size());
      if (count > s.config.restart.limit) {
        s.wanted = false;
        set_state(s, State::Failed, Level::Error,
                  why + "; that is " + std::to_string(count) + " times within " +
                      format_duration(s.config.restart.window) + ", giving up");
      } else {
        Millis delay = backoff_delay(s.config.restart, count);
        set_state(s, State::Backoff, Level::Warning, why + "; restarting in " + (delay < Millis(1000) ? std::to_string(delay.count()) + " ms" : format_duration(delay)));
        set_timer(s, delay, [this](Service& again) {
          ++again.restarts;
          launch(again);
          reconcile();
        });
      }
    }
  }
  reconcile();
}

// --------------------------------------------------------------------- helpers

void Supervisor::set_state(Service& s, State to, Level level, const std::string& text) {
  if (!can_change(s.state, to))
    journal_.add(Level::Error, s.config.name,
                 std::string("bug: unexpected change from ") + to_string(s.state) + " to " + to_string(to));
  s.state = to;
  journal_.add(level, s.config.name, text);
}

void Supervisor::set_timer(Service& s, Millis delay, std::function<void(Service&)> action) {
  clear_timer(s);
  s.timer = loop_.after(delay, [&s, action = std::move(action)] {
    s.timer.reset();
    action(s);
  });
}

void Supervisor::clear_timer(Service& s) {
  if (s.timer) loop_.cancel(*s.timer);
  s.timer.reset();
}

void Supervisor::close_fd(UniqueFd& fd) {
  if (!fd) return;
  loop_.unwatch(fd.get());
  fd.reset();
}

void Supervisor::read_output(Service& s) {
  char buf[16384];
  // A bounded number of rounds, so that one very chatty service cannot starve the rest
  // of the event loop.
  for (int round = 0; round < 8; ++round) {
    ssize_t n = ::read(s.output.get(), buf, sizeof buf);
    if (n == 0) close_fd(s.output);
    if (n <= 0) return;
    for (ssize_t i = 0; i < n; ++i) {
      if (buf[i] == '\n' || s.partial_line.size() >= kMaxLineLength) add_log_line(s, std::exchange(s.partial_line, {}));
      if (buf[i] != '\n' && buf[i] != '\r') s.partial_line += buf[i];
    }
  }
}

void Supervisor::add_log_line(Service& s, std::string text) {
  LogLine line{wall_ms(), std::move(text)};
  log_.write(s.config.name + ".log", format_time(line.time_ms, true) + " " + line.text);
  if (output_listener_) output_listener_(s.config.name, line);
  s.log.push_back(std::move(line));
  if (s.log.size() > kLogLinesKept) s.log.pop_front();
}

Json Supervisor::log_lines(const std::string& name, size_t count) const {
  auto it = services_.find(name);
  if (it == services_.end()) throw std::runtime_error("there is no service called '" + name + "'");
  const auto& log = it->second.log;
  Json out = Json::array();
  for (size_t i = log.size() > count ? log.size() - count : 0; i < log.size(); ++i)
    out.push(Json::object({{"time", log[i].time_ms}, {"text", log[i].text}}));
  return out;
}

Json Supervisor::info(const Service& s) const {
  const ServiceConfig& c = s.config;
  static const char* kPolicies[] = {"never", "on-failure", "always"};
  return Json::object({
      {"name", c.name},
      {"state", to_string(s.state)},
      {"pid", s.pid},
      {"command", join(c.command, " ")},
      {"user", c.user},
      {"uptime", has_process(s.state) ? wall_ms() - s.started_ms : 0},
      {"restarts", s.restarts},
      {"policy", kPolicies[static_cast<int>(c.restart.policy)]},
      {"last_exit", s.last_exit},
      {"needs", Json::strings(c.needs)},
      {"after", Json::strings(c.after)},
      {"attached", s.attached},
      {"from_file", s.from_file},
      {"isolation", describe(c.isolation)},
      {"memory_limit", c.limits.memory},
      {"cpu_limit", c.limits.cpu},
      {"pids_limit", c.limits.pids},
  });
}

}  // namespace nexus
