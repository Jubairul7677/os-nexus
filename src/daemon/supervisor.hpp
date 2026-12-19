// Starts, watches, restarts and stops services. Runs entirely on the event loop.
//
// The supervisor is "level triggered": requests and process exits only update what is
// wanted or what is true, and reconcile() then moves every service one step closer to
// what is wanted. Ordering by dependency follows from the rules in step(), so there is
// no separate code path for "start everything" or "shut everything down".
#pragma once

#include <functional>
#include <map>
#include <string>
#include <vector>

#include "core/event_loop.hpp"
#include "core/log_writer.hpp"
#include "daemon/journal.hpp"
#include "daemon/service.hpp"

namespace nexus {

class Supervisor {
 public:
  using OutputListener = std::function<void(const std::string& service, const LogLine& line)>;

  Supervisor(EventLoop& loop, LogWriter& log, Journal& journal, const CgroupRoot& cgroups, std::string default_user);
  ~Supervisor();

  // Adds, updates and removes services so that they match the given files.
  void load(const std::map<std::string, ServiceConfig>& configs);

  // All of these throw std::runtime_error with a message meant for the user.
  void add(const ServiceConfig& config);                   // start a service without a file
  void attach(const std::string& name, pid_t pid, RestartPolicy policy);
  void start(const std::string& name);
  void stop(const std::string& name);
  void restart(const std::string& name);
  void pause(const std::string& name);
  void resume(const std::string& name);
  void remove(const std::string& name);

  // Called for every child that ends, before it is reaped. False if it is not ours.
  bool on_child_exit(pid_t pid, ExitStatus status);

  void shut_down(std::function<void()> done);  // call again to stop waiting politely
  bool manages(pid_t pid) const;
  std::vector<pid_t> members(const Service& service) const;  // every process that belongs to it

  const std::map<std::string, Service>& services() const { return services_; }
  Json info(const Service& service) const;
  Json log_lines(const std::string& name, size_t count) const;
  void set_output_listener(OutputListener listener) { output_listener_ = std::move(listener); }

 private:
  Service& find(const std::string& name);
  std::map<std::string, Service>::iterator forget(std::map<std::string, Service>::iterator it);
  void reconcile();
  bool step(Service& s);
  void launch(Service& s);
  void begin_stop(Service& s);
  void kill_everything(Service& s);
  void finished(Service& s, ExitStatus status);
  void became_ready(Service& s);

  void check_exec(Service& s);
  void read_output(Service& s);
  void add_log_line(Service& s, std::string text);
  void set_state(Service& s, State to, Level level, const std::string& text);
  void set_timer(Service& s, Millis delay, std::function<void(Service&)> action);
  void clear_timer(Service& s);
  void close_fd(UniqueFd& fd);
  void check_dependencies(const ServiceConfig* extra) const;

  EventLoop& loop_;
  LogWriter& log_;
  Journal& journal_;
  const CgroupRoot& cgroups_;
  std::string default_user_;
  std::map<std::string, Service> services_;
  OutputListener output_listener_;
  std::function<void()> on_shut_down_;
  bool reconciling_ = false;
  bool again_ = false;
};

}  // namespace nexus
