#include "proc/sandbox.hpp"

#include <arpa/inet.h>
#include <fcntl.h>
#include <linux/audit.h>
#include <linux/capability.h>
#include <linux/seccomp.h>
#include <net/if.h>
#include <sched.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cerrno>
#include <cstddef>
#include <cstring>

namespace nexus::sandbox {

int enter_filesystem(const char* rootfs, bool private_proc) {
  // By default mounts propagate between namespaces. Turn that off first, or our
  // private mounts would appear on the host.
  if (::mount(nullptr, "/", nullptr, MS_REC | MS_PRIVATE, nullptr) != 0) return -1;

  if (rootfs) {
    // pivot_root() needs the new root to be a mount point, so bind it onto itself.
    if (::mount(rootfs, rootfs, nullptr, MS_BIND | MS_REC, nullptr) != 0) return -1;
    if (::chdir(rootfs) != 0) return -1;
    // Devices every program expects. Skipped if the image has no file to mount on.
    ::mount("/dev/null", "dev/null", nullptr, MS_BIND, nullptr);
    ::mount("/dev/zero", "dev/zero", nullptr, MS_BIND, nullptr);
    ::mount("/dev/urandom", "dev/urandom", nullptr, MS_BIND, nullptr);
    // With "." for both arguments the old root ends up stacked on the new one, and
    // detaching it leaves no path back to the host's files (see pivot_root(2)).
    if (::syscall(SYS_pivot_root, ".", ".") != 0) return -1;
    if (::umount2(".", MNT_DETACH) != 0) return -1;
    if (::chdir("/") != 0) return -1;
  }
  if (private_proc) {
    // /proc shows the pid namespace of whoever mounted it, so it needs a fresh mount.
    if (::mount("proc", "/proc", "proc", MS_NOSUID | MS_NODEV | MS_NOEXEC, nullptr) != 0) return -1;
  }
  if (::mount("tmpfs", "/tmp", "tmpfs", MS_NOSUID | MS_NODEV, "mode=1777,size=64m") != 0 && errno != ENOENT)
    return -1;
  return 0;
}

int bring_up_loopback() {
  // A new network namespace has only "lo", and it starts switched off.
  int fd = ::socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
  if (fd < 0) return -1;
  ifreq request{};
  std::memcpy(request.ifr_name, "lo", 3);
  int result = ::ioctl(fd, SIOCGIFFLAGS, &request);
  if (result == 0) {
    request.ifr_flags |= IFF_UP;
    result = ::ioctl(fd, SIOCSIFFLAGS, &request);
  }
  int saved = errno;
  ::close(fd);
  errno = saved;
  return result;
}

int drop_capabilities() {
  // Emptying the bounding set means that even a root process gets no capabilities
  // back when it calls exec.
  for (int cap = 0; cap <= 63; ++cap)
    if (::prctl(PR_CAPBSET_DROP, cap, 0, 0, 0) != 0 && errno == EPERM) break;  // we are not privileged anyway
  ::prctl(PR_CAP_AMBIENT, PR_CAP_AMBIENT_CLEAR_ALL, 0, 0, 0);
  __user_cap_header_struct header{_LINUX_CAPABILITY_VERSION_3, 0};
  __user_cap_data_struct data[2]{};
  return static_cast<int>(::syscall(SYS_capset, &header, data));
}

std::vector<sock_filter> build_filter() {
#if defined(__x86_64__)
  constexpr unsigned kArch = AUDIT_ARCH_X86_64;
#elif defined(__aarch64__)
  constexpr unsigned kArch = AUDIT_ARCH_AARCH64;
#else
#error "seccomp filter: unsupported CPU architecture"
#endif
  // Calls that administer the machine or that have often been used to break out of
  // containers. An ordinary service never needs them.
  static const int kDenied[] = {
      SYS_reboot, SYS_kexec_load, SYS_init_module, SYS_finit_module, SYS_delete_module,
      SYS_swapon, SYS_swapoff, SYS_mount, SYS_umount2, SYS_pivot_root, SYS_setns, SYS_unshare,
      SYS_ptrace, SYS_process_vm_writev, SYS_bpf, SYS_perf_event_open, SYS_userfaultfd,
      SYS_keyctl, SYS_add_key, SYS_request_key, SYS_open_by_handle_at, SYS_settimeofday,
      SYS_clock_settime, SYS_acct, SYS_quotactl, SYS_syslog, SYS_kexec_file_load,
      // The newer way to mount. Refusing only mount() would leave this door open.
      SYS_open_tree, SYS_move_mount, SYS_fsopen, SYS_fsconfig, SYS_fsmount, SYS_fspick,
#ifdef SYS_mount_setattr
      SYS_mount_setattr,
#endif
  };
  auto load = [](unsigned offset) { return sock_filter(BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offset)); };
  auto give = [](unsigned action) { return sock_filter(BPF_STMT(BPF_RET | BPF_K, action)); };
  const unsigned refuse = SECCOMP_RET_ERRNO | EPERM;

  std::vector<sock_filter> code;
  // System call numbers differ per architecture, so check that before the number.
  code.push_back(load(offsetof(seccomp_data, arch)));
  code.push_back(BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, kArch, 1, 0));
  code.push_back(give(SECCOMP_RET_KILL_PROCESS));
  code.push_back(load(offsetof(seccomp_data, nr)));
  // x86-64 also accepts "x32" numbers, which would bypass the list below.
  code.push_back(BPF_JUMP(BPF_JMP | BPF_JGE | BPF_K, 0x40000000, 0, 1));
  code.push_back(give(refuse));
  for (int nr : kDenied) {
    code.push_back(BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, static_cast<unsigned>(nr), 0, 1));
    code.push_back(give(refuse));
  }
  // clone() creates threads and processes, but can also create namespaces. In a new user
  // namespace a process is root again, so that use must be refused. A filter can look at
  // plain arguments, but not follow pointers, and clone3() passes its flags through one.
  // So clone3() is declared missing, and the C library falls back to clone().
  constexpr unsigned kNamespaces = CLONE_NEWUSER | CLONE_NEWPID | CLONE_NEWNS | CLONE_NEWUTS | CLONE_NEWIPC | CLONE_NEWNET | CLONE_NEWCGROUP;
  code.push_back(BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, SYS_clone3, 0, 1));
  code.push_back(give(SECCOMP_RET_ERRNO | ENOSYS));
  code.push_back(BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, SYS_clone, 0, 4));
  code.push_back(load(offsetof(seccomp_data, args)));  // the flags are the first argument
  code.push_back(BPF_JUMP(BPF_JMP | BPF_JSET | BPF_K, kNamespaces, 0, 1));
  code.push_back(give(refuse));
  code.push_back(give(SECCOMP_RET_ALLOW));
  code.push_back(give(SECCOMP_RET_ALLOW));
  return code;
}

int install_filter(const sock_filter* code, unsigned short length) {
  sock_fprog program{length, const_cast<sock_filter*>(code)};
  return ::prctl(PR_SET_SECCOMP, SECCOMP_MODE_FILTER, &program, 0, 0);
}

void run_init(int child) {
  // The first process of a pid namespace is special. The kernel ignores signals it has
  // no handler for (so SIGTERM would do nothing to most programs), and it inherits
  // every orphan in the namespace and has to reap it. That is why the service runs as
  // process 2, under this loop.
  ::prctl(PR_SET_NAME, "nexus-init", 0, 0, 0);
  // There is no exec here to close the daemon's descriptors for us. Keeping copies
  // would hold its client connections and the service's own pipes open.
  ::syscall(SYS_close_range, 0U, ~0U, 0U);
  sigset_t all;
  ::sigfillset(&all);  // already blocked by the caller, so signals wait for us here
  for (;;) {
    int signal = ::sigwaitinfo(&all, nullptr);
    if (signal < 0) continue;
    if (signal != SIGCHLD) {
      ::kill(child, signal);
      continue;
    }
    int status = 0;
    for (pid_t pid; (pid = ::waitpid(-1, &status, WNOHANG)) > 0;) {
      if (pid != child) continue;  // an orphan, reaped
      // Shell convention, decoded again by the daemon. Our exit also makes the kernel
      // kill everything that is left in the namespace.
      ::_exit(WIFSIGNALED(status) ? 128 + WTERMSIG(status) : WEXITSTATUS(status));
    }
  }
}

}  // namespace nexus::sandbox
