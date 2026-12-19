// nexus-demo: small programs that misbehave on purpose, for demonstrations and tests.
#include <errno.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

namespace {

void say(const std::string& text) {
  std::puts(text.c_str());
  std::fflush(stdout);
}

void nap(int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }

int number(int argc, char** argv, int index, int fallback) { return argc > index ? std::atoi(argv[index]) : fallback; }

constexpr const char* kUsage = R"(usage: nexus-demo <what>
  steady               print a line every second
  crash [MS] [CODE]    exit with CODE after MS milliseconds
  segfault             crash with SIGSEGV
  burn                 use 100% of a CPU
  leak [MB_PER_S]      allocate more and more memory
  forkbomb             create processes until it is stopped from doing so
  family               create children, and one that detaches itself from us
  stubborn             ignore SIGTERM
  ready [MS]           report ready on file descriptor 3 after MS milliseconds
  who                  show what this process can see of the system
)";

}  // namespace

int main(int argc, char** argv) {
  std::string what = argc > 1 ? argv[1] : "";
  if (what == "steady") {
    for (int i = 1;; ++i, nap(1000)) say("tick " + std::to_string(i));
  }
  if (what == "crash") {
    int ms = number(argc, argv, 2, 1000), code = number(argc, argv, 3, 1);
    say("going to fail in " + std::to_string(ms) + " ms");
    nap(ms);
    say("error: something went wrong");
    return code;
  }
  if (what == "segfault") {
    nap(200);
    ::raise(SIGSEGV);
  }
  if (what == "burn") {
    say("using all the CPU time I can get");
    for (;;) __asm__ volatile("");  // the compiler may not remove this
  }
  if (what == "leak") {
    size_t step = static_cast<size_t>(number(argc, argv, 2, 5)) * 1024 * 1024 / 10;
    for (size_t total = 0, round = 1;; ++round, nap(100)) {
      char* memory = static_cast<char*>(std::malloc(step));
      if (!memory) return 1;
      std::memset(memory, 1, step);  // memory only counts once it has been written to
      total += step;
      if (round % 10 == 0) say("holding " + std::to_string(total / 1048576) + " MB");
    }
  }
  if (what == "forkbomb") {
    int created = 0;
    for (;;) {
      pid_t pid = ::fork();
      if (pid == 0) {
        ::pause();
        ::_exit(0);
      }
      if (pid < 0) {
        say("fork refused after " + std::to_string(created) + " processes: " + std::strerror(errno));
        nap(2000);
      } else {
        ++created;
      }
    }
  }
  if (what == "family") {
    for (int i = 0; i < 2; ++i)
      if (::fork() == 0) {
        if (i == 0 && ::fork() == 0) {}
        for (;;) ::pause();
      }
    // A classic double fork into a new session: no process group signal reaches it.
    pid_t middle = ::fork();
    if (middle == 0) {
      ::setsid();
      if (::fork() > 0) ::_exit(0);
      for (;;) ::pause();
    }
    ::waitpid(middle, nullptr, 0);
    say("the family is complete");
    for (;;) ::pause();
  }
  if (what == "stubborn") {
    ::signal(SIGTERM, [](int) {
      const char text[] = "SIGTERM? No, thank you.\n";
      [[maybe_unused]] ssize_t n = ::write(1, text, sizeof text - 1);
    });
    say("I do not react to SIGTERM");
    for (;;) ::pause();
  }
  if (what == "ready") {
    int ms = number(argc, argv, 2, 1000);
    say("preparing for " + std::to_string(ms) + " ms");
    nap(ms);
    if (::write(3, "ready\n", 6) != 6) say("nobody asked for a readiness report");
    ::close(3);
    say("ready");
    for (;;) ::pause();
  }
  if (what == "who") {
    char host[256] = "";
    ::gethostname(host, sizeof host);
    say("pid " + std::to_string(::getpid()) + ", uid " + std::to_string(::getuid()) + ", host " + host);
    say("processes I can see:");
    std::fflush(stdout);
    return std::system("ls /proc | grep -c '^[0-9]'; grep CapEff /proc/self/status; cat /proc/net/dev | tail -n +3 | cut -d: -f1; ls /tmp | wc -l");
  }
  std::fputs(kUsage, stderr);
  return 2;
}
