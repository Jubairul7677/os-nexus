#include "proc/procfs.hpp"

#include <dirent.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <sstream>

#include "util/sys.hpp"
#include "util/text.hpp"

namespace nexus {

int cpu_count() {
  static const int count = static_cast<int>(std::max(1L, ::sysconf(_SC_NPROCESSORS_ONLN)));
  return count;
}

long ticks_per_second() {
  static const long ticks = ::sysconf(_SC_CLK_TCK);
  return ticks;
}

std::vector<pid_t> list_pids() {
  std::vector<pid_t> out;
  auto close_dir = [](DIR* d) { ::closedir(d); };
  std::unique_ptr<DIR, decltype(close_dir)> dir(::opendir("/proc"), close_dir);
  if (!dir) return out;
  while (dirent* entry = ::readdir(dir.get()))
    if (pid_t pid = std::atoi(entry->d_name); pid > 0) out.push_back(pid);
  return out;
}

std::optional<ProcInfo> parse_stat(const std::string& text) {
  // Format: pid (name) state ppid ... The name may itself contain spaces and
  // parentheses, so everything is measured from the *last* closing parenthesis.
  size_t open = text.find('('), close = text.rfind(')');
  if (open == std::string::npos || close == std::string::npos || close < open) return std::nullopt;
  ProcInfo p;
  p.pid = std::atoi(text.c_str());
  p.name = text.substr(open + 1, close - open - 1);
  std::vector<std::string> f = split_words(std::string_view(text).substr(close + 1));
  if (f.size() < 22) return std::nullopt;
  // f[0] is field 3 in proc(5), so field N is f[N - 3].
  auto field = [&](size_t n) { return std::strtoull(f[n - 3].c_str(), nullptr, 10); };
  constexpr unsigned long long kKernelThreadFlag = 0x00200000;  // PF_KTHREAD
  static const uint64_t page = static_cast<uint64_t>(::sysconf(_SC_PAGESIZE));
  p.state = f[0][0];
  p.ppid = static_cast<pid_t>(field(4));
  p.kernel_thread = field(9) & kKernelThreadFlag;
  p.minor_faults = field(10);
  p.major_faults = field(12);
  p.cpu_ticks = field(14) + field(15);
  p.nice = std::atoi(f[19 - 3].c_str());
  p.threads = static_cast<int>(field(20));
  p.start_ticks = field(22);
  p.memory = f.size() > 21 ? field(24) * page : 0;
  return p;
}

std::optional<ProcInfo> read_process(pid_t pid) {
  std::string dir = "/proc/" + std::to_string(pid);
  auto text = read_file(dir + "/stat");
  if (!text) return std::nullopt;  // it exited between listing and reading: normal
  auto info = parse_stat(*text);
  struct stat st {};
  if (info && ::stat(dir.c_str(), &st) == 0) info->uid = st.st_uid;
  return info;
}

namespace {
std::vector<std::string> read_nul_list(const std::string& path) {
  auto text = read_file(path);
  std::vector<std::string> out;
  if (!text) return out;
  for (size_t at = 0; at < text->size();) {
    size_t end = text->find('\0', at);
    if (end == std::string::npos) end = text->size();
    out.push_back(text->substr(at, end - at));
    at = end + 1;
  }
  return out;
}
}  // namespace

std::vector<std::string> read_cmdline(pid_t pid) {
  return read_nul_list("/proc/" + std::to_string(pid) + "/cmdline");
}

std::vector<std::string> read_environ(pid_t pid) {
  return read_nul_list("/proc/" + std::to_string(pid) + "/environ");
}

std::string read_cwd(pid_t pid) {
  char buf[4096];
  ssize_t n = ::readlink(("/proc/" + std::to_string(pid) + "/cwd").c_str(), buf, sizeof buf);
  return n > 0 ? std::string(buf, static_cast<size_t>(n)) : "/";
}

std::vector<pid_t> descendants(const std::vector<ProcInfo>& all, pid_t root) {
  std::multimap<pid_t, pid_t> children;
  for (auto& p : all) children.emplace(p.ppid, p.pid);
  std::vector<pid_t> out{root};
  for (size_t i = 0; i < out.size(); ++i) {  // breadth-first; `out` is also the queue
    auto [from, to] = children.equal_range(out[i]);
    for (auto it = from; it != to; ++it) out.push_back(it->second);
  }
  out.erase(out.begin());
  return out;
}

namespace {
// Reads "some avg10=1.23" from /proc/pressure/<resource>.
double read_pressure(const char* resource) {
  auto text = read_file(std::string("/proc/pressure/") + resource);
  double value = -1;
  if (text) std::sscanf(text->c_str(), "some avg10=%lf", &value);
  return value;
}
}  // namespace

SystemInfo read_system() {
  SystemInfo s;
  if (auto text = read_file("/proc/stat")) {
    std::istringstream in(*text);
    std::string label;
    in >> label;
    uint64_t value = 0;
    // user nice system idle iowait irq softirq steal
    for (int i = 0; i < 8 && in >> value; ++i) {
      s.cpu_total += value;
      if (i == 3 || i == 4) s.cpu_idle += value;
    }
  }
  if (auto text = read_file("/proc/meminfo")) {
    std::istringstream in(*text);
    std::string key, unit;
    uint64_t kib = 0;
    while (in >> key >> kib) {
      std::getline(in, unit);
      if (key == "MemTotal:") s.memory_total = kib * 1024;
      else if (key == "MemAvailable:") s.memory_available = kib * 1024;
      else if (key == "SwapTotal:") s.swap_total = kib * 1024;
      else if (key == "SwapFree:") s.swap_free = kib * 1024;
    }
  }
  if (auto text = read_file("/proc/loadavg")) s.load1 = std::atof(text->c_str());
  if (auto text = read_file("/proc/uptime")) s.uptime = std::atof(text->c_str());
  struct statvfs fs {};
  if (::statvfs("/", &fs) == 0) {
    s.disk_used = static_cast<uint64_t>(fs.f_blocks - fs.f_bfree) * fs.f_frsize;
    s.disk_free = static_cast<uint64_t>(fs.f_bavail) * fs.f_frsize;
  }
  s.pressure_cpu = read_pressure("cpu");
  s.pressure_memory = read_pressure("memory");
  return s;
}

}  // namespace nexus
