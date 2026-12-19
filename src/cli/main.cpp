// nexus: the command-line client.
#include <fcntl.h>
#include <sched.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cstdio>
#include <fstream>
#include <functional>
#include <iostream>
#include <map>
#include <stdexcept>
#include <vector>

#include "cli/client.hpp"
#include "util/sys.hpp"
#include "util/text.hpp"

using namespace nexus;

namespace {

constexpr const char* kUsage = R"(usage: nexus <command> [arguments]

See what is going on
  status                     all services and the state of the system
  tree NAME                  every process of a service
  logs NAME [-f] [-n N]      output of a service (-f: keep following)
  events [-f] [-n N]         what happened
  dashboard                  print the address of the dashboard

Control services
  start | stop | restart | pause | resume NAME
  run NAME [options] -- COMMAND...     start something that has no service file
      --memory 64M  --cpu 50%  --pids 20  --nice N
      --restart never|on-failure|always
      --isolate              own processes, files, network and hostname
      --rootfs DIR           use DIR as the root directory
      --user USER  --env KEY=VALUE  --directory DIR
  attach NAME PID [--restart]          take over a process that is already running
  enter NAME [COMMAND...]              run a command inside an isolated service
  remove NAME                forget a service started with 'run' or 'attach'
  reload                     read the service files again
  shutdown                   stop all services and the daemon

CPU scheduling
  schedule [FILE] [--quantum MS] [--policy NAME] [--real] [--scale N]
      compare the policies on a workload, simulated or with real processes.
      FILE has one process per line: name arrival burst [priority [io_every io_time]]

Add --json to status, tree, logs or events for machine-readable output.
)";

// ------------------------------------------------------------------- arguments

// Splits arguments into options and the rest. Everything after "--" is left alone.
struct Arguments {
  std::vector<std::string> words;
  std::map<std::string, std::vector<std::string>> options;
  std::vector<std::string> rest;

  Arguments(int argc, char** argv, int from) {
    static const std::vector<std::string> flags{"-f", "--json", "--isolate", "--real", "-h", "--help"};
    for (int i = from; i < argc; ++i) {
      std::string a = argv[i];
      // For 'enter', everything after the service name belongs to the command: nexus enter box ps -e
      if (std::string(argv[1]) == "enter" && words.size() == 1) {
        rest.assign(argv + i + (a == "--" ? 1 : 0), argv + argc);
        return;
      }
      if (a == "--") {
        rest.assign(argv + i + 1, argv + argc);
        return;
      }
      bool flag = std::find(flags.begin(), flags.end(), a) != flags.end();
      // For 'attach', --restart stands alone. For 'run' it takes a value.
      if (a == "--restart" && std::string(argv[1]) == "attach") flag = true;
      if (a.size() > 1 && a[0] == '-' && !flag) {
        if (i + 1 >= argc) throw std::runtime_error(a + " needs a value");
        options[a].emplace_back(argv[++i]);
      } else if (flag) {
        options[a].emplace_back("yes");
      } else {
        words.push_back(a);
      }
    }
  }
  bool has(const std::string& name) const { return options.contains(name); }
  std::string get(const std::string& name, const std::string& fallback = "") const {
    auto it = options.find(name);
    return it == options.end() ? fallback : it->second.back();
  }
  const std::string& word(size_t i, const char* what) const {
    if (i >= words.size()) throw std::runtime_error(std::string("missing ") + what + ", see 'nexus help'");
    return words[i];
  }
  void allow(std::initializer_list<const char*> known) const {
    for (auto& [name, values] : options)
      if (std::find(known.begin(), known.end(), name) == known.end()) throw std::runtime_error("unknown option " + name);
  }
};

// --------------------------------------------------------------------- printing

bool use_color() {
  static const bool on = ::isatty(STDOUT_FILENO) && !std::getenv("NO_COLOR");
  return on;
}

std::string paint(const std::string& text, const char* code) {
  return use_color() ? std::string("\033[") + code + "m" + text + "\033[0m" : text;
}

const char* state_color(const std::string& state) {
  if (state == "running") return "32";
  if (state == "failed") return "31";
  if (state == "backoff" || state == "paused" || state == "waiting") return "33";
  if (state == "starting" || state == "stopping") return "36";
  return "90";
}

// Columns as wide as their content. `paint_cell` may colour a cell after padding.
void print_table(const std::vector<std::vector<std::string>>& rows, const std::vector<bool>& right,
                 const std::function<std::string(size_t row, size_t column, const std::string& padded)>& paint_cell = {}) {
  std::vector<size_t> width(rows.at(0).size(), 0);
  for (auto& row : rows)
    for (size_t c = 0; c < row.size(); ++c) width[c] = std::max(width[c], row[c].size());
  for (size_t r = 0; r < rows.size(); ++r) {
    std::string line;
    for (size_t c = 0; c < rows[r].size(); ++c) {
      std::string pad(width[c] - rows[r][c].size(), ' ');
      std::string cell = right[c] ? pad + rows[r][c] : rows[r][c] + (c + 1 < rows[r].size() ? pad : "");
      if (r == 0) cell = paint(cell, "1");
      else if (paint_cell) cell = paint_cell(r, c, cell);
      line += (c ? "  " : "") + cell;
    }
    std::cout << line << "\n";
  }
}

std::string fixed(double value, int digits = 1) {
  char buf[32];
  std::snprintf(buf, sizeof buf, "%.*f", digits, value);
  return buf;
}

// -------------------------------------------------------------------- commands

int show_status(Client& client, const Arguments& args) {
  Json reply = client.call(Json::object({{"cmd", "status"}}));
  if (args.has("--json")) return std::cout << reply.dump() << "\n", 0;
  const Json& sys = reply["system"];
  std::cout << sys["host"].str() << "  CPU " << fixed(sys["cpu"].num(), 0) << "% of " << sys["cpus"].integer() << "  memory "
            << format_size(static_cast<uint64_t>(sys["memory_used"].num())) << " of "
            << format_size(static_cast<uint64_t>(sys["memory_total"].num())) << "  processes " << sys["processes"].integer() << "\n";
  if (auto note = sys["limits_note"].str(); !note.empty()) std::cout << paint("note: " + note, "33") << "\n";
  std::cout << "\n";
  if (reply["services"].items().empty()) {
    std::cout << "No services. Start one with: nexus run hello -- sleep 60\n";
    return 0;
  }
  std::vector<std::vector<std::string>> rows{{"SERVICE", "STATE", "PID", "CPU", "MEMORY", "PROCS", "RESTARTS", "UP", "ISOLATION"}};
  for (auto& s : reply["services"].items()) {
    bool alive = s["pid"].integer() > 0;
    bool measured = alive && s["pids"].integer() > 0;  // not yet in its first second
    std::string memory = measured ? format_size(static_cast<uint64_t>(s["memory"].num())) : "-";
    if (double limit = s["memory_limit"].num(); limit > 0) memory += "/" + format_size(static_cast<uint64_t>(limit));
    rows.push_back({s["name"].str(), s["state"].str(), alive ? std::to_string(s["pid"].integer()) : "-",
                    measured ? fixed(s["cpu"].num()) + "%" : "-", memory, measured ? std::to_string(s["pids"].integer()) : "-",
                    std::to_string(s["restarts"].integer()), alive ? format_duration(Millis(s["uptime"].integer())) : "-",
                    s["isolation"].str().empty() ? "-" : s["isolation"].str()});
  }
  print_table(rows, {false, false, true, true, true, true, true, true, false}, [&](size_t r, size_t c, const std::string& cell) {
    return c == 1 ? paint(cell, state_color(rows[r][1])) : cell;
  });
  for (auto& s : reply["services"].items())
    if ((s["state"].str() == "failed" || s["state"].str() == "backoff") && !s["last_exit"].str().empty())
      std::cout << "\n" << paint(s["name"].str(), "1") << ": " << s["last_exit"].str() << "\n";
  return 0;
}

int show_tree(Client& client, const Arguments& args) {
  Json reply = client.call(Json::object({{"cmd", "tree"}, {"name", args.word(0, "service name")}}));
  if (args.has("--json")) return std::cout << reply.dump() << "\n", 0;
  const auto& all = reply["processes"].items();
  if (all.empty()) return std::cout << "not running\n", 0;
  auto is_member = [&](int64_t pid) { return std::any_of(all.begin(), all.end(), [&](auto& p) { return p["pid"].integer() == pid; }); };
  std::function<void(const Json&, std::string, bool, bool)> print = [&](const Json& p, std::string indent, bool last, bool top) {
    std::cout << indent << (top ? "" : last ? "└─ " : "├─ ") << paint(std::to_string(p["pid"].integer()), "36") << " "
              << p["command"].str(p["name"].str()) << "  " << paint(p["state"].str(), "90") << "\n";
    std::vector<const Json*> children;
    for (auto& c : all)
      if (c["ppid"].integer() == p["pid"].integer()) children.push_back(&c);
    for (size_t i = 0; i < children.size(); ++i)
      print(*children[i], indent + (top ? "" : last ? "   " : "│  "), i + 1 == children.size(), false);
  };
  for (auto& p : all)
    if (!is_member(p["ppid"].integer())) print(p, "", true, true);
  return 0;
}

void print_event(const Json& e) {
  std::string level = e["level"].str();
  const char* color = level == "error" ? "31" : level == "warning" ? "33" : level == "good" ? "32" : "0";
  std::cout << paint(format_time(e["time"].integer(), false), "90") << "  " << paint(e["source"].str(), "1") << "  "
            << paint(e["text"].str(), color) << std::endl;
}

void print_line(const Json& l) {
  std::cout << paint(format_time(l["time"].integer(), false), "90") << "  " << l["text"].str() << std::endl;
}

int show_stream(Client& client, const Arguments& args, bool events) {
  Json request = Json::object({{"cmd", events ? "events" : "logs"}, {"count", parse_int(args.get("-n", "50"), 1, 500)}});
  if (!events) request.set("name", args.word(0, "service name"));
  if (args.has("-f")) request.set("follow", events ? "event" : "output");
  Json reply = client.call(request);
  if (args.has("--json") && !args.has("-f")) return std::cout << reply.dump() << "\n", 0;
  for (auto& item : reply[events ? "events" : "lines"].items()) events ? print_event(item) : print_line(item);
  while (args.has("-f")) {
    Json item = client.receive();
    events ? print_event(item) : print_line(item);
  }
  return 0;
}

int run_service(Client& client, const Arguments& args) {
  args.allow({"--memory", "--cpu", "--pids", "--nice", "--restart", "--isolate", "--rootfs", "--user", "--env", "--directory", "--hostname"});
  if (args.rest.empty()) throw std::runtime_error("put the command after --, for example: nexus run hello -- sleep 60");
  Json request = Json::object({{"cmd", "run"}, {"name", args.word(0, "service name")}, {"command", Json::strings(args.rest)}});
  for (const char* key : {"memory", "cpu", "pids", "nice", "user", "directory", "hostname"})
    if (auto value = args.get(std::string("--") + key); !value.empty()) request.set(key, value);
  if (args.has("--restart")) request.set("restart", args.get("--restart"));
  if (args.has("--rootfs")) {
    char* path = ::realpath(args.get("--rootfs").c_str(), nullptr);
    if (!path) throw std::runtime_error("no such directory: " + args.get("--rootfs"));
    request.set("rootfs", std::string(path));
    ::free(path);
  }
  if (args.has("--isolate")) request.set("isolate", true);
  if (args.has("--env")) request.set("env", Json::strings(args.options.at("--env")));
  client.call(request);
  // Wait a moment, so that a typing error in the command is reported right here.
  for (int i = 0; i < 20; ++i) {
    ::usleep(25'000);
    Json status = client.call(Json::object({{"cmd", "status"}}));
    for (auto& s : status["services"].items()) {
      if (s["name"].str() != args.words[0]) continue;
      std::string state = s["state"].str();
      if (state == "starting") break;
      if (state == "failed" || state == "backoff") throw std::runtime_error(args.words[0] + ": " + s["last_exit"].str(state));
      std::cout << args.words[0] << " is " << state;
      if (s["pid"].integer() > 0) std::cout << " (process " << s["pid"].integer() << ")";
      std::cout << "\n";
      return 0;
    }
  }
  std::cout << args.words[0] << " is starting\n";
  return 0;
}

// Joins the namespaces of a running service, like `docker exec`.
int enter_service(Client& client, const Arguments& args) {
  Json status = client.call(Json::object({{"cmd", "status"}}));
  pid_t pid = -1;
  for (auto& s : status["services"].items())
    if (s["name"].str() == args.word(0, "service name")) pid = static_cast<pid_t>(s["pid"].integer());
  if (pid <= 0) throw std::runtime_error("'" + args.words[0] + "' is not running");
  std::vector<std::string> command(args.words.begin() + 1, args.words.end());
  command.insert(command.end(), args.rest.begin(), args.rest.end());
  if (command.empty()) command = {"/bin/sh"};

  // Only join the ones that differ from ours. Joining our own user namespace fails.
  int flags = 0;
  const std::pair<const char*, int> kinds[] = {{"user", CLONE_NEWUSER}, {"mnt", CLONE_NEWNS}, {"uts", CLONE_NEWUTS},
                                               {"ipc", CLONE_NEWIPC}, {"net", CLONE_NEWNET}, {"pid", CLONE_NEWPID}};
  for (auto [name, flag] : kinds) {
    struct stat mine {}, theirs {};
    if (::stat((std::string("/proc/self/ns/") + name).c_str(), &mine) != 0 ||
        ::stat(("/proc/" + std::to_string(pid) + "/ns/" + name).c_str(), &theirs) != 0)
      throw std::runtime_error("no permission to enter it (try sudo)");
    if (mine.st_ino != theirs.st_ino) flags |= flag;
  }
  if (!flags) throw std::runtime_error("'" + args.words[0] + "' is not isolated, there is nothing to enter");
  UniqueFd target(check(pidfd_open(pid), "pidfd_open"));
  check(::setns(target.get(), flags), "enter the namespaces (try sudo)");
  // Joining a pid namespace only affects children, so the command needs a new process.
  pid_t child = check(::fork(), "fork");
  if (child == 0) {
    if (::chdir("/") != 0) ::_exit(126);
    std::vector<char*> argv;
    for (auto& word : command) argv.push_back(word.data());
    argv.push_back(nullptr);
    ::execvp(argv[0], argv.data());
    std::perror(argv[0]);
    ::_exit(127);
  }
  int result = 0;
  while (::waitpid(child, &result, 0) < 0 && errno == EINTR) {}
  return WIFEXITED(result) ? WEXITSTATUS(result) : 128 + WTERMSIG(result);
}

// ------------------------------------------------------------------ scheduling

Json read_workload(const std::string& path) {
  Json tasks = Json::array();
  if (path.empty()) {  // the example from the project proposal
    for (auto [name, burst] : {std::pair{"P1", 6}, {"P2", 4}, {"P3", 2}})
      tasks.push(Json::object({{"name", name}, {"arrival", 0}, {"burst", burst}, {"priority", 0}}));
    return tasks;
  }
  std::ifstream in(path);
  if (!in) throw std::runtime_error("cannot read " + path);
  int number = 0;
  for (std::string line; std::getline(in, line);) {
    ++number;
    std::vector<std::string> f = split_words(line.substr(0, line.find('#')));
    if (f.empty()) continue;
    if (f.size() < 3) throw std::runtime_error(path + ":" + std::to_string(number) + ": expected name, arrival and burst");
    Json task = Json::object({{"name", f[0]}});
    const char* keys[] = {"arrival", "burst", "priority", "io_every", "io_time"};
    for (size_t i = 1; i < f.size() && i <= 5; ++i) task.set(keys[i - 1], parse_int(f[i], 0, 1'000'000));
    tasks.push(std::move(task));
  }
  return tasks;
}

void print_gantt(const Json& run) {
  constexpr int kWidth = 72;
  double end = std::max(run["makespan"].num(), 1e-9);
  std::string line(kWidth, '.');
  for (auto& s : run["timeline"].items()) {
    int from = static_cast<int>(s["start"].num() / end * kWidth), to = static_cast<int>(s["end"].num() / end * kWidth + 0.5);
    const char* letters = "ABCDEFGHIJKLMNOPQRST";
    for (int i = from; i < std::min(std::max(to, from + 1), kWidth); ++i) line[static_cast<size_t>(i)] = letters[s["task"].integer() % 20];
  }
  std::cout << "  " << run["policy"].str() << std::string(10 - std::min<size_t>(run["policy"].str().size(), 9), ' ');
  for (char c : line) std::cout << (c == '.' ? std::string("·") : paint(std::string(1, c), std::to_string(31 + (c - 'A') % 6).c_str()));
  std::cout << "\n";
}

int compare_schedules(Client& client, const Arguments& args) {
  args.allow({"--quantum", "--policy", "--real", "--scale", "--json"});
  bool real = args.has("--real");
  Json tasks = read_workload(args.words.empty() ? "" : args.words[0]);
  std::vector<std::string> policies{"fcfs", "sjf", "srtf", "rr", "priority", "mlfq", "fair"};
  if (real) policies.emplace_back("linux");
  if (args.has("--policy")) policies = {args.get("--policy")};

  std::vector<Json> runs;
  for (auto& policy : policies) {
    if (real && ::isatty(STDERR_FILENO)) std::cerr << "running " << policy << "...   \r" << std::flush;
    runs.push_back(client.call(Json::object({{"cmd", real ? "schedule_real" : "schedule"}, {"policy", policy}, {"tasks", tasks},
                                             {"quantum", parse_int(args.get("--quantum", "2"), 1, 100'000)},
                                             {"scale", parse_int(args.get("--scale", "20"), 1, 1000)}})));
  }
  if (real && ::isatty(STDERR_FILENO)) std::cerr << "                       \r";
  if (args.has("--json")) {
    Json out = Json::array();
    for (auto& run : runs) out.push(run);
    return std::cout << out.dump() << "\n", 0;
  }
  std::cout << (real ? "Real processes on one CPU" : "Simulation") << ", times in ms" << (real ? " (scaled back)" : "") << "\n\n";
  size_t i = 0;
  for (auto& t : tasks.items()) {
    std::cout << "  " << paint(std::string(1, static_cast<char>('A' + i % 20)), std::to_string(31 + i % 6).c_str()) << " = " << t["name"].str();
    ++i;
  }
  std::cout << "\n\n";
  for (auto& run : runs) print_gantt(run);
  std::cout << "\n";
  std::vector<std::vector<std::string>> rows{{"POLICY", "WAITING", "TURNAROUND", "RESPONSE", "SWITCHES", "FAIRNESS"}};
  for (auto& r : runs)
    rows.push_back({r["policy"].str(), fixed(r["avg_waiting"].num(), 2), fixed(r["avg_turnaround"].num(), 2),
                    fixed(r["avg_response"].num(), 2), std::to_string(r["switches"].integer()), fixed(r["fairness"].num(), 2)});
  print_table(rows, {false, true, true, true, true, true});
  double worst = 0;
  for (auto& r : runs) worst = std::max(worst, r["interference"].num());
  if (real && worst > 10)
    std::cout << "\n" << paint("note: other programs took up to " + fixed(worst, 0) + "% of this CPU meanwhile, so the real runs are slower than they should be", "33") << "\n";
  return 0;
}

int run(int argc, char** argv) {
  std::string command = argc > 1 ? argv[1] : "help";
  if (command == "help" || command == "-h" || command == "--help") return std::cout << kUsage, 0;
  Arguments args(argc, argv, 2);
  if (args.has("-h") || args.has("--help")) return std::cout << kUsage, 0;
  std::string socket = default_socket_path();
  Client client(socket);

  if (command == "status") return args.allow({"--json"}), show_status(client, args);
  if (command == "tree") return args.allow({"--json"}), show_tree(client, args);
  if (command == "logs") return args.allow({"-f", "-n", "--json"}), show_stream(client, args, false);
  if (command == "events") return args.allow({"-f", "-n", "--json"}), show_stream(client, args, true);
  if (command == "run") return run_service(client, args);
  if (command == "enter") return enter_service(client, args);
  if (command == "schedule") return compare_schedules(client, args);
  if (command == "dashboard") {
    auto url = read_file(socket.substr(0, socket.rfind('/')) + "/dashboard.url");
    if (!url) throw std::runtime_error("the dashboard is off, or you may not read its address (try sudo)");
    return std::cout << *url << "\n", 0;
  }
  if (command == "attach") {
    args.allow({"--restart"});
    client.call(Json::object({{"cmd", "attach"}, {"name", args.word(0, "service name")},
                              {"pid", parse_int(args.word(1, "process number"), 2, 1L << 22)}, {"restart", args.has("--restart")}}));
    return std::cout << "attached to process " << args.words[1] << "\n", 0;
  }
  for (const char* plain : {"start", "stop", "restart", "pause", "resume", "remove"})
    if (command == plain) {
      args.allow({});
      client.call(Json::object({{"cmd", command}, {"name", args.word(0, "service name")}}));
      return 0;
    }
  if (command == "reload" || command == "shutdown") return args.allow({}), client.call(Json::object({{"cmd", command}})), 0;
  throw std::runtime_error("unknown command '" + command + "', see 'nexus help'");
}

}  // namespace

int main(int argc, char** argv) {
  try {
    return run(argc, argv);
  } catch (const std::exception& e) {
    std::cerr << "nexus: " << e.what() << std::endl;
    return 1;
  }
}
