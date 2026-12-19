#include "proc/spawn.hpp"

#include <fcntl.h>
#include <grp.h>
#include <linux/sched.h>
#include <pwd.h>
#include <sched.h>
#include <signal.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <cerrno>
#include <climits>
#include <cstdlib>
#include <cstring>
#include <stdexcept>

#include "proc/sandbox.hpp"
#include "util/sys.hpp"
#include "util/text.hpp"

namespace nexus {

namespace {

enum Stage { kHold, kUserIds, kHostname, kFilesystem, kNetwork, kInit, kStdio, kLimits, kUser, kHarden, kDirectory, kExec };
constexpr const char* kStageNames[] = {
    "wait for the daemon", "become root in the user namespace", "set the hostname", "set up the private filesystem",
    "set up the private network", "start the init process", "set up input and output", "apply limits",
    "switch user", "drop privileges", "enter the working directory", "run the command"};

// Everything the child needs, prepared in advance so that it never allocates.
struct Plan {
  std::vector<char*> argv, envp;
  std::vector<std::string> candidates;  // where the program could be, following $PATH
  const char* directory = nullptr;
  const char* rootfs = nullptr;
  const char* hostname = nullptr;
  bool switch_user = false;
  uid_t uid = 0;
  gid_t gid = 0;
  std::vector<gid_t> groups;
  std::vector<sock_filter> filter;
};

std::vector<char*> pointers(const std::vector<std::string>& strings) {
  std::vector<char*> out;
  for (auto& s : strings) out.push_back(const_cast<char*>(s.c_str()));
  out.push_back(nullptr);
  return out;
}

Plan make_plan(const SpawnRequest& r) {
  Plan plan;
  plan.argv = pointers(r.command);
  plan.envp = pointers(r.env);
  const std::string& program = r.command.at(0);
  if (program.find('/') != std::string::npos) {
    plan.candidates.push_back(program);
  } else {
    std::string path = "/usr/local/bin:/usr/bin:/bin:/usr/sbin:/sbin";
    for (auto& e : r.env)
      if (e.starts_with("PATH=")) path = e.substr(5);
    for (auto& dir : split(path, ':')) plan.candidates.push_back(dir + "/" + program);
  }
  if (!r.directory.empty()) plan.directory = r.directory.c_str();
  if (!r.isolation.rootfs.empty()) plan.rootfs = r.isolation.rootfs.c_str();
  if (!r.isolation.hostname.empty()) plan.hostname = r.isolation.hostname.c_str();
  if (!r.user.empty()) {
    passwd* pw = ::getpwnam(r.user.c_str());
    if (!pw) throw std::runtime_error("unknown user '" + r.user + "'");
    plan.uid = pw->pw_uid;
    plan.gid = pw->pw_gid;
    plan.switch_user = plan.uid != ::geteuid();
    int count = 64;
    plan.groups.resize(static_cast<size_t>(count));
    ::getgrouplist(pw->pw_name, pw->pw_gid, plan.groups.data(), &count);
    plan.groups.resize(static_cast<size_t>(std::min(count, 64)));
  }
  if (r.isolation.harden) plan.filter = sandbox::build_filter();
  return plan;
}

pid_t clone_process(uint64_t flags, int* pidfd) {
  clone_args args{};
  args.flags = flags;
  args.pidfd = reinterpret_cast<uint64_t>(pidfd);
  args.exit_signal = SIGCHLD;
  return static_cast<pid_t>(::syscall(SYS_clone3, &args, sizeof args));
}

// Runs in the child. See sandbox.hpp for why it uses nothing but system calls.
[[noreturn]] void child_main(const SpawnRequest& r, const Plan& plan, bool user_ns, int go, int status) {
  auto fail = [&](Stage stage) {
    ExecError error{stage, errno};
    [[maybe_unused]] ssize_t n = ::write(status, &error, sizeof error);
    ::_exit(127);
  };

  // Undo the daemon's signal setup, which survives both fork and exec.
  struct sigaction standard {};
  standard.sa_handler = SIG_DFL;
  for (int s = 1; s < NSIG; ++s) ::sigaction(s, &standard, nullptr);
  ::prctl(PR_SET_PDEATHSIG, SIGKILL);  // if the daemon dies, so do we
  ::setsid();                          // own session and process group

  char byte = 0;
  if (::read(go, &byte, 1) != 1) ::_exit(127);  // the daemon gave up on us

  const Isolation& iso = r.isolation;
  // Until now our uid had no meaning inside the new user namespace. The daemon has
  // written the mapping by this point, so we can become its root.
  if (user_ns && (::setresgid(0, 0, 0) != 0 || ::setresuid(0, 0, 0) != 0)) fail(kUserIds);
  if (plan.hostname && ::sethostname(plan.hostname, ::strlen(plan.hostname)) != 0) fail(kHostname);
  if (iso.mount && sandbox::enter_filesystem(plan.rootfs, iso.pid) != 0) fail(kFilesystem);
  if (iso.net && sandbox::bring_up_loopback() != 0) fail(kNetwork);

  sigset_t signals;
  if (iso.pid) {
    ::sigfillset(&signals);
    ::sigprocmask(SIG_SETMASK, &signals, nullptr);
    pid_t child = raw_fork();
    if (child < 0) fail(kInit);
    if (child > 0) {
      sandbox::run_init(child);
    }
    ::prctl(PR_SET_PDEATHSIG, SIGKILL);
  }
  ::sigemptyset(&signals);
  ::sigprocmask(SIG_SETMASK, &signals, nullptr);

  int null = ::open("/dev/null", O_RDWR);
  if (null >= 0) ::dup2(null, STDIN_FILENO);
  int out = r.output_fd >= 0 ? r.output_fd : null;
  if (out >= 0 && (::dup2(out, STDOUT_FILENO) < 0 || ::dup2(out, STDERR_FILENO) < 0)) fail(kStdio);
  if (null > STDERR_FILENO) ::close(null);
  // dup2 clears close-on-exec on the copy. If it already is fd 3, clear it by hand.
  if (r.ready_fd == 3) ::fcntl(3, F_SETFD, 0);
  else if (r.ready_fd >= 0 && ::dup2(r.ready_fd, 3) < 0) fail(kStdio);

  if (r.max_files) {
    rlimit limit{r.max_files, r.max_files};
    if (::setrlimit(RLIMIT_NOFILE, &limit) != 0) fail(kLimits);
  }
  if (r.nice && ::setpriority(PRIO_PROCESS, 0, r.nice) != 0) fail(kLimits);

  if (plan.switch_user && !user_ns) {
    // Groups first: after setuid we would no longer be allowed to change them.
    if (::syscall(SYS_setgroups, plan.groups.size(), plan.groups.data()) != 0) fail(kUser);
    if (::syscall(SYS_setresgid, plan.gid, plan.gid, plan.gid) != 0) fail(kUser);
    if (::syscall(SYS_setresuid, plan.uid, plan.uid, plan.uid) != 0) fail(kUser);
    ::prctl(PR_SET_PDEATHSIG, SIGKILL);  // changing user resets it
  }
  if (plan.directory && ::chdir(plan.directory) != 0) fail(kDirectory);
  if (iso.harden) {
    if (sandbox::drop_capabilities() != 0) fail(kHarden);
    if (::prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0) fail(kHarden);
    if (sandbox::install_filter(plan.filter.data(), static_cast<unsigned short>(plan.filter.size())) != 0) fail(kHarden);
  }

  int error = ENOENT;
  for (auto& path : plan.candidates) {
    ::execve(path.c_str(), plan.argv.data(), plan.envp.data());
    if (errno != ENOENT && errno != ENOTDIR) error = errno;  // e.g. found but not executable
  }
  errno = error;
  fail(kExec);
  ::_exit(127);
}

void write_id_maps(pid_t pid, uid_t outside_uid, gid_t outside_gid) {
  std::string dir = "/proc/" + std::to_string(pid);
  // setgroups has to be switched off before an unprivileged user may map a group.
  write_file(dir + "/setgroups", "deny");
  if (!write_file(dir + "/uid_map", "0 " + std::to_string(outside_uid) + " 1")) throw_errno("write uid_map");
  if (!write_file(dir + "/gid_map", "0 " + std::to_string(outside_gid) + " 1")) throw_errno("write gid_map");
}

}  // namespace

pid_t raw_fork() { return clone_process(0, nullptr); }

std::string describe(const ExecError& e) {
  bool known = e.stage >= 0 && e.stage < static_cast<int>(std::size(kStageNames));
  return std::string("could not ") + (known ? kStageNames[e.stage] : "start") + ": " + std::strerror(e.error);
}

Spawned spawn(const SpawnRequest& request, const std::function<void(pid_t)>& before_exec) {
  Plan plan = make_plan(request);
  const Isolation& iso = request.isolation;
  // Only root may create most namespaces. An ordinary user may still create a user
  // namespace, is "root" inside it, and can then create the others.
  bool user_ns = iso.user || (iso.namespaces() && ::geteuid() != 0);

  uint64_t flags = CLONE_PIDFD;
  if (iso.pid) flags |= CLONE_NEWPID;
  if (iso.mount) flags |= CLONE_NEWNS;
  if (iso.uts) flags |= CLONE_NEWUTS;
  if (iso.ipc) flags |= CLONE_NEWIPC;
  if (iso.net) flags |= CLONE_NEWNET;
  if (user_ns) flags |= CLONE_NEWUSER;

  Pipe go = make_pipe();      // daemon -> child: "you may continue"
  Pipe status = make_pipe();  // child -> daemon: what went wrong; closed by a successful exec
  // A signal that arrived in the child before it reset its handlers would go to the
  // daemon's signalfd setup. All signals stay blocked until the child is ready.
  sigset_t all, previous;
  ::sigfillset(&all);
  ::pthread_sigmask(SIG_SETMASK, &all, &previous);
  int pidfd = -1;
  pid_t pid = clone_process(flags, &pidfd);
  if (pid == 0) {
    ::close(go.write_end.get());  // otherwise our own copy would hide the daemon's death
    child_main(request, plan, user_ns, go.read_end.get(), status.write_end.get());
  }
  int clone_error = errno;
  ::pthread_sigmask(SIG_SETMASK, &previous, nullptr);
  if (pid < 0) {
    errno = clone_error;
    throw_errno(clone_error == EPERM && user_ns ? "this system does not let ordinary users create namespaces"
                                                : "clone3");
  }

  Spawned out;
  out.pid = pid;
  out.pidfd.reset(pidfd);
  out.has_init = iso.pid;
  try {
    if (user_ns) {
      constexpr uid_t kNobody = 65534;
      bool root = ::geteuid() == 0;
      uid_t uid = plan.switch_user ? plan.uid : root ? kNobody : ::geteuid();
      gid_t gid = plan.switch_user ? plan.gid : root ? kNobody : ::getegid();
      write_id_maps(pid, uid, gid);
    }
    if (before_exec) before_exec(pid);
  } catch (...) {
    pidfd_send_signal(out.pidfd.get(), SIGKILL);  // SIGCHLD handling reaps it
    throw;
  }
  [[maybe_unused]] ssize_t n = ::write(go.write_end.get(), "g", 1);
  out.exec_status = std::move(status.read_end);
  set_nonblocking(out.exec_status.get());
  return out;
}

}  // namespace nexus
