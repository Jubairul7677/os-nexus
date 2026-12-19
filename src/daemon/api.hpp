// Everything the daemon can be asked to do. The command-line tool (Unix socket) and
// the dashboard (HTTP) both send the same JSON requests here:
//
//   {"cmd": "start", "name": "web"}   ->   {"ok": true, ...}
//                                          {"ok": false, "error": "..."}
#pragma once

#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <thread>

#include "core/bounded_queue.hpp"
#include "core/event_loop.hpp"
#include "daemon/journal.hpp"
#include "daemon/optimizer.hpp"
#include "daemon/real_run.hpp"
#include "daemon/sampler.hpp"
#include "daemon/supervisor.hpp"
#include "util/json.hpp"

namespace nexus {

struct Caller {
  bool may_control = false;  // false: may look, but not change anything
};

class Api {
 public:
  using Reply = std::function<void(Json)>;
  // Receives {"type": "live" | "event" | "output", ...} as things happen.
  using Listener = std::function<void(const std::string& type, const Json& message)>;

  struct Actions {  // things only main() can do
    std::function<void()> reload;
    std::function<void()> shut_down;
  };

  Api(EventLoop& loop, Supervisor& supervisor, Journal& journal, const CgroupRoot& cgroups, LogWriter& log, Actions actions);
  ~Api();

  // Calls `reply` exactly once, either immediately or later from the event loop.
  void handle(const Json& request, const Caller& caller, Reply reply);
  void add_listener(Listener listener) { listeners_.push_back(std::move(listener)); }
  bool on_child_exit(pid_t pid);

 private:
  struct Command {
    bool changes_something;
    std::function<void(const Json& request, const Reply& reply)> run;
  };

  void register_commands();
  void simple(const std::string& name, bool changes, std::function<Json(const Json&)> run);
  void in_lab(const std::string& name, Json (*run)(const Json&));
  void on_sample();
  void broadcast(const std::string& type, const Json& message);

  Json status() const;
  Json moment(const Snapshot& snapshot) const;
  Json service_list() const;
  Json process_list() const;
  Json process_details(pid_t pid) const;
  Json service_tree(const std::string& name) const;
  Json advice() const;
  void signal_process(const Json& request, int signal, const char* verb);
  void renice(const Json& request);
  void run_for_real(const Json& request, const Reply& reply);

  EventLoop& loop_;
  Supervisor& supervisor_;
  Journal& journal_;
  const CgroupRoot& cgroups_;
  LogWriter& log_;
  Actions actions_;
  std::map<std::string, Command> commands_;
  std::vector<Listener> listeners_;
  Optimizer optimizer_;
  std::unique_ptr<RealRun> real_run_;
  int samples_ = 0;
  std::deque<Json> history_;  // the last two minutes, for the overview chart

  // Synchronization demos block while their threads run, so they get a thread of
  // their own. It is fed through the same bounded queue that the demos are about.
  BoundedQueue<std::function<void()>> lab_queue_{4};
  std::thread lab_thread_;
  Sampler sampler_;  // last: its thread calls into this object
};

}  // namespace nexus
