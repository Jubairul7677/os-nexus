// What a managed service looks like, and the parser for service files.
#pragma once

#include <csignal>
#include <cstdint>
#include <map>
#include <string>
#include <vector>

#include "util/json.hpp"
#include "util/text.hpp"

namespace nexus {

enum class RestartPolicy { Never, OnFailure, Always };
enum class ReadyWhen { Started, Signalled };  // Signalled: the service writes to fd 3

struct RestartRules {
  RestartPolicy policy = RestartPolicy::OnFailure;
  Millis delay{500};        // first wait; doubles after every further failure
  Millis max_delay{30'000};
  int limit = 5;            // give up after this many failures...
  Millis window{60'000};    // ...within this much time
  bool operator==(const RestartRules&) const = default;
};

struct Limits {
  uint64_t memory = 0;  // bytes, 0 = unlimited
  double cpu = 0;       // CPUs, 0.5 = half of one, 0 = unlimited
  int pids = 0;         // processes and threads, 0 = unlimited
  uint64_t files = 0;   // open files per process, 0 = inherit
  bool operator==(const Limits&) const = default;
};

struct Isolation {
  bool pid = false;    // own process numbers: the service sees only itself
  bool mount = false;  // own mounts, with a private /tmp
  bool uts = false;    // own hostname
  bool ipc = false;    // own shared memory and semaphores
  bool net = false;    // own network stack, loopback only
  bool user = false;   // own user ids: root inside is nobody outside
  bool harden = false; // no capabilities, no new privileges, system call filter
  std::string hostname;
  std::string rootfs;  // directory that becomes "/"
  bool namespaces() const { return pid || mount || uts || ipc || net || user; }
  bool operator==(const Isolation&) const = default;
};

struct ServiceConfig {
  std::string name;
  std::vector<std::string> command;
  std::string directory;
  std::string user;
  std::vector<std::string> env;        // KEY=VALUE
  bool autostart = true;
  std::vector<std::string> needs;      // must be ready first; if one fails, so do we
  std::vector<std::string> after;      // only affects ordering
  ReadyWhen ready = ReadyWhen::Started;
  Millis ready_timeout{30'000};        // for Signalled: how long to wait for it
  int stop_signal = SIGTERM;
  Millis stop_timeout{5000};           // then SIGKILL
  int nice = 0;
  RestartRules restart;
  Limits limits;
  Isolation isolation;
  bool operator==(const ServiceConfig&) const = default;
};

// Both throw std::runtime_error that names the file and line.
ServiceConfig parse_service(const std::string& text, const std::string& file, const std::string& name);
std::map<std::string, ServiceConfig> load_services(const std::string& directory);

// Builds a service from a `run` request sent by the CLI or dashboard.
ServiceConfig service_from_json(const Json& request);

bool valid_name(std::string_view name);
std::string describe(const Isolation& isolation);

}  // namespace nexus
