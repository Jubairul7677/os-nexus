// nexusd: sets everything up, then hands control to the event loop.
#include <fcntl.h>
#include <pwd.h>
#include <signal.h>
#include <sys/file.h>
#include <sys/prctl.h>
#include <sys/random.h>
#include <sys/signalfd.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <optional>
#include <stdexcept>

#include "core/event_loop.hpp"
#include "core/log_writer.hpp"
#include "daemon/api.hpp"
#include "daemon/http_server.hpp"
#include "daemon/journal.hpp"
#include "daemon/socket_server.hpp"
#include "daemon/supervisor.hpp"
#include "util/sys.hpp"

#ifndef NEXUS_WEB_DIR
#define NEXUS_WEB_DIR "web"
#endif

using namespace nexus;

namespace {

constexpr const char* kUsage = R"(usage: nexusd [options]

  -s, --services DIR   read service files (*.conf) from DIR
  -p, --port N         port for the dashboard (default 7070, 0 = no dashboard)
  -l, --logs DIR       where to write logs
  -r, --runtime DIR    where to keep the control socket
  -w, --web DIR        where the dashboard's files are
  -d, --daemon         run in the background
  -h, --help           show this text
)";

// Installed, the dashboard's files are in <prefix>/share/nexus/web. Otherwise they are
// still where they were at compile time.
std::string default_web_dir() {
  auto installed = std::filesystem::read_symlink("/proc/self/exe").parent_path().parent_path() / "share/nexus/web";
  return std::filesystem::exists(installed) ? installed.string() : NEXUS_WEB_DIR;
}

struct Options {
  std::string services, logs, runtime, web = default_web_dir();
  int port = 7070;
  bool background = false;
  bool services_given = false;
};

std::string home_dir() {
  const char* home = std::getenv("HOME");
  return home ? home : "/tmp";
}

Options parse_options(int argc, char** argv) {
  Options o;
  bool root = ::geteuid() == 0;
  o.runtime = default_runtime_dir(::geteuid());
  o.logs = root ? "/var/log/nexus" : home_dir() + "/.local/state/nexus";
  o.services = root ? "/etc/nexus/services" : home_dir() + "/.config/nexus/services";
  if (const char* socket = std::getenv("NEXUS_SOCKET"); socket && *socket)
    o.runtime = std::filesystem::absolute(socket).parent_path();
  for (int i = 1; i < argc; ++i) {
    std::string a = argv[i];
    auto value = [&]() -> std::string {
      if (i + 1 >= argc) throw std::runtime_error(a + " needs a value");
      return argv[++i];
    };
    if (a == "-s" || a == "--services") o.services = std::filesystem::absolute(value()), o.services_given = true;
    else if (a == "-p" || a == "--port") o.port = static_cast<int>(parse_int(value(), 0, 65535));
    else if (a == "-l" || a == "--logs") o.logs = std::filesystem::absolute(value());
    else if (a == "-r" || a == "--runtime") o.runtime = std::filesystem::absolute(value());
    else if (a == "-w" || a == "--web") o.web = std::filesystem::absolute(value());
    else if (a == "-d" || a == "--daemon") o.background = true;
    else if (a == "-h" || a == "--help") std::cout << kUsage, std::exit(0);
    else throw std::runtime_error("unknown option " + a + "\n" + kUsage);
  }
  return o;
}

// Only one daemon per runtime directory. The kernel releases the lock when the process
// ends, however it ends, so there can be no stale lock after a crash.
UniqueFd lock_pid_file(const std::string& path) {
  UniqueFd fd(check(::open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0644), path));
  if (::flock(fd.get(), LOCK_EX | LOCK_NB) != 0) {
    auto pid = read_file(path);
    throw std::runtime_error("nexusd is already running (process " + std::string(trim(pid.value_or("?"))) + ")");
  }
  check(::ftruncate(fd.get(), 0), "truncate " + path);
  std::string pid = std::to_string(::getpid()) + "\n";
  check(::write(fd.get(), pid.data(), pid.size()), "write " + path);
  return fd;
}

// The secret that the dashboard must present. Kept across restarts, so that a page
// that is still open keeps working.
std::string load_token(const std::string& path) {
  struct stat st {};
  if (::stat(path.c_str(), &st) == 0 && st.st_uid == ::geteuid() && (st.st_mode & 077) == 0) {
    std::string token(trim(read_file(path).value_or("")));
    if (token.size() == 32 && token.find_first_not_of("0123456789abcdef") == std::string::npos) return token;
  }
  unsigned char random[16];
  check(::getrandom(random, sizeof random, 0), "getrandom");
  std::string token;
  for (unsigned char byte : random) {
    char hex[3];
    std::snprintf(hex, sizeof hex, "%02x", byte);
    token += hex;
  }
  ::unlink(path.c_str());
  UniqueFd fd(check(::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600), path));
  check(::write(fd.get(), token.data(), token.size()), "write " + path);
  return token;
}

// Goes into the background in the traditional way: fork, start a new session, fork
// again so that we can never regain a terminal. The first process waits until the
// daemon is really up, so that a start-up error still reaches the user.
UniqueFd go_to_background() {
  Pipe up = make_pipe();
  if (check(::fork(), "fork") > 0) {
    up.write_end.reset();
    char message[512];
    ssize_t n;
    bool ok = false;
    while ((n = ::read(up.read_end.get(), message, sizeof message)) > 0) {
      ok = true;
      [[maybe_unused]] ssize_t w = ::write(STDOUT_FILENO, message, static_cast<size_t>(n));
    }
    ::_exit(ok ? 0 : 1);
  }
  ::setsid();
  if (check(::fork(), "fork") > 0) ::_exit(0);
  check(::chdir("/"), "chdir /");
  return std::move(up.write_end);
}

int run(int argc, char** argv) {
  Options options = parse_options(argc, argv);
  UniqueFd up;
  if (options.background) up = go_to_background();

  std::filesystem::create_directories(options.logs);
  bool created = std::filesystem::create_directories(options.runtime);
  if (created) ::chmod(options.runtime.c_str(), 0755);
  struct stat st {};
  if (::stat(options.runtime.c_str(), &st) != 0 || st.st_uid != ::geteuid())
    throw std::runtime_error(options.runtime + " belongs to another user");
  UniqueFd lock = lock_pid_file(options.runtime + "/nexusd.pid");

  // Signals are read from a descriptor like any other event. They have to be blocked
  // before the first thread starts, because threads inherit the signal mask.
  sigset_t signals;
  ::sigemptyset(&signals);
  for (int s : {SIGCHLD, SIGTERM, SIGINT, SIGHUP}) ::sigaddset(&signals, s);
  ::pthread_sigmask(SIG_BLOCK, &signals, nullptr);
  ::signal(SIGPIPE, SIG_IGN);
  struct sigaction child_action {};
  child_action.sa_handler = SIG_DFL;
  child_action.sa_flags = SA_NOCLDSTOP;  // we stop workers all the time, only tell us about exits
  ::sigaction(SIGCHLD, &child_action, nullptr);
  // Orphaned grandchildren become our children, so that we can reap them.
  ::prctl(PR_SET_CHILD_SUBREAPER, 1);

  // Started with sudo, the daemon itself is root, but a service should not silently
  // become root as well. It runs as the person who typed the command.
  std::string default_user;
  if (const char* sudo = std::getenv("SUDO_USER"); ::geteuid() == 0 && sudo && std::strcmp(sudo, "root") != 0) default_user = sudo;

  // At start-up, whatever is left in our cgroup from a crashed run is killed. So the name
  // must be ours alone: it depends on the whole runtime path, which the lock protects.
  char group[40] = "nexus";
  if (options.runtime != default_runtime_dir(0))
    std::snprintf(group, sizeof group, "nexus-%016zx", std::hash<std::string>{}(options.runtime));
  CgroupRoot cgroups(group);
  LogWriter log(options.logs);
  EventLoop loop;
  Journal journal(log);
  Supervisor supervisor(loop, log, journal, cgroups, default_user);

  auto read_services = [&]() -> std::map<std::string, ServiceConfig> {
    if (!options.services_given && !std::filesystem::exists(options.services)) return {};
    return load_services(options.services);
  };
  auto shut_down = [&] {
    journal.add(Level::Info, "nexusd", "shutting down");
    supervisor.shut_down([&] { loop.stop(); });
  };
  auto reload = [&] {
    supervisor.load(read_services());
    journal.add(Level::Info, "nexusd", "service files read again");
  };
  Api api(loop, supervisor, journal, cgroups, log, {reload, shut_down});
  SocketServer socket(loop, api, options.runtime + "/nexus.sock");
  std::optional<HttpServer> http;
  std::string url_file = options.runtime + "/dashboard.url", text;
  if (options.port) {
    std::string token = load_token(options.runtime + "/token");
    http.emplace(loop, api, options.port, options.web, token);
    // After the '#', so that the browser keeps the token to itself: that part of an
    // address is never sent to a server or written to a log.
    std::string url = "http://localhost:" + std::to_string(options.port) + "/#" + token;
    ::unlink(url_file.c_str());
    UniqueFd fd(check(::open(url_file.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600), url_file));
    check(::write(fd.get(), url.data(), url.size()), "write " + url_file);
    text = "Dashboard: " + url + "\n";
  } else {
    ::unlink(url_file.c_str());
  }

  UniqueFd signal_fd(check(::signalfd(-1, &signals, SFD_CLOEXEC | SFD_NONBLOCK), "signalfd"));
  loop.watch(signal_fd.get(), EPOLLIN, [&](uint32_t) {
    signalfd_siginfo info{};
    while (::read(signal_fd.get(), &info, sizeof info) == sizeof info) {
      if (info.ssi_signo == SIGTERM || info.ssi_signo == SIGINT) shut_down();
      if (info.ssi_signo == SIGHUP) {
        try {
          reload();
        } catch (const std::exception& e) {
          journal.add(Level::Error, "nexusd", std::string("not reloaded: ") + e.what());
        }
      }
    }
    // Several exits can be merged into one SIGCHLD, so always collect all of them.
    for (;;) {
      siginfo_t child{};
      // WNOWAIT: look without reaping. While the zombie exists its pid stays taken, so
      // the handler can still safely signal the process group.
      if (::waitid(P_ALL, 0, &child, WEXITED | WNOHANG | WNOWAIT) != 0 || child.si_pid == 0) break;
      ExitStatus status;
      (child.si_code == CLD_EXITED ? status.code : status.signal) = child.si_status;
      if (!supervisor.on_child_exit(child.si_pid, status)) api.on_child_exit(child.si_pid);
      ::waitpid(child.si_pid, nullptr, 0);
    }
  });

  if (!options.background)
    journal.subscribe([](const Event& e) {
      std::cout << format_time(e.time_ms, false) << "  " << e.source << ": " << e.text << std::endl;
    });
  journal.add(Level::Info, "nexusd", "started as process " + std::to_string(::getpid()));
  if (!cgroups.note().empty()) journal.add(Level::Warning, "nexusd", cgroups.note());
  supervisor.load(read_services());

  if (!options.background) std::cout << text << "Control:   nexus status\n" << std::flush;
  if (options.background) {
    std::string message = text + "nexusd is running in the background (process " + std::to_string(::getpid()) + ")\n";
    check(::write(up.get(), message.data(), message.size()), "report to parent");
    up.reset();
    int null = ::open("/dev/null", O_RDWR);
    for (int fd = 0; fd <= 2; ++fd) ::dup2(null, fd);
    if (null > 2) ::close(null);
  }
  loop.run();
  ::unlink(url_file.c_str());
  std::cout << "nexusd stopped" << std::endl;
  return 0;
}

}  // namespace

int main(int argc, char** argv) {
  try {
    return run(argc, argv);
  } catch (const std::exception& e) {
    std::cerr << "nexusd: " << e.what() << std::endl;
    return 1;
  }
}
