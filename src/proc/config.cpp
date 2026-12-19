#include "proc/config.hpp"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <functional>
#include <sstream>
#include <stdexcept>

#include "util/sys.hpp"

namespace nexus {

bool valid_name(std::string_view name) {
  // Names become file and cgroup names, so "../x" must be impossible.
  if (name.empty() || name.size() > 31 || name[0] == '.' || name[0] == '-') return false;
  return std::all_of(name.begin(), name.end(), [](unsigned char c) {
    return std::isalnum(c) || c == '-' || c == '_' || c == '.';
  });
}

namespace {

RestartPolicy parse_policy(std::string_view s) {
  if (s == "never" || s == "no") return RestartPolicy::Never;
  if (s == "on-failure") return RestartPolicy::OnFailure;
  if (s == "always") return RestartPolicy::Always;
  throw std::invalid_argument("'" + std::string(s) + "' must be never, on-failure or always");
}

void enable_namespaces(Isolation& iso, const std::vector<std::string>& names) {
  for (auto& n : names) {
    if (n == "pid") iso.pid = true;
    else if (n == "mount") iso.mount = true;
    else if (n == "uts") iso.uts = true;
    else if (n == "ipc") iso.ipc = true;
    else if (n == "net") iso.net = true;
    else if (n == "user") iso.user = true;
    else if (n == "all") iso.pid = iso.mount = iso.uts = iso.ipc = iso.net = true;
    else throw std::invalid_argument("unknown namespace '" + n + "' (pid, mount, uts, ipc, net, user, all)");
  }
}

void finish(ServiceConfig& c) {
  if (!valid_name(c.name))
    throw std::invalid_argument("bad service name '" + c.name + "': use up to 31 letters, digits, - _ or .");
  if (c.command.empty()) throw std::invalid_argument("'command' is missing");
  // A private /proc needs its own mount namespace, and so does a new root directory.
  if (c.isolation.pid || !c.isolation.rootfs.empty()) c.isolation.mount = true;
  if (!c.isolation.hostname.empty()) c.isolation.uts = true;
}

using Setter = std::function<void(ServiceConfig&, std::string_view)>;

// Every key a service file may contain, as "section.key".
const std::map<std::string, Setter, std::less<>>& setters() {
  using C = ServiceConfig;
  using V = std::string_view;
  static const std::map<std::string, Setter, std::less<>> table{
      {"service.command", [](C& c, V v) { c.command = split_command(v); }},
      {"service.directory", [](C& c, V v) { c.directory = v; }},
      {"service.user", [](C& c, V v) { c.user = v; }},
      {"service.env", [](C& c, V v) {
         if (v.find('=') == V::npos) throw std::invalid_argument("env must look like KEY=VALUE");
         c.env.emplace_back(v);
       }},
      {"service.autostart", [](C& c, V v) { c.autostart = parse_bool(v); }},
      {"service.needs", [](C& c, V v) { c.needs = split_words(v); }},
      {"service.after", [](C& c, V v) { c.after = split_words(v); }},
      {"service.ready", [](C& c, V v) {
         if (v == "start") c.ready = ReadyWhen::Started;
         else if (v == "fd") c.ready = ReadyWhen::Signalled;
         else throw std::invalid_argument("ready must be start or fd");
       }},
      {"service.ready_timeout", [](C& c, V v) { c.ready_timeout = parse_duration(v); }},
      {"service.stop_signal", [](C& c, V v) { c.stop_signal = parse_signal(v); }},
      {"service.stop_timeout", [](C& c, V v) { c.stop_timeout = parse_duration(v); }},
      {"service.nice", [](C& c, V v) { c.nice = static_cast<int>(parse_int(v, -20, 19)); }},
      {"restart.policy", [](C& c, V v) { c.restart.policy = parse_policy(v); }},
      {"restart.delay", [](C& c, V v) { c.restart.delay = parse_duration(v); }},
      {"restart.max_delay", [](C& c, V v) { c.restart.max_delay = parse_duration(v); }},
      {"restart.limit", [](C& c, V v) { c.restart.limit = static_cast<int>(parse_int(v, 1, 1000)); }},
      {"restart.window", [](C& c, V v) { c.restart.window = parse_duration(v); }},
      {"limits.memory", [](C& c, V v) { c.limits.memory = parse_size(v); }},
      {"limits.cpu", [](C& c, V v) { c.limits.cpu = parse_cpu(v); }},
      {"limits.pids", [](C& c, V v) { c.limits.pids = static_cast<int>(parse_int(v, 1, 1'000'000)); }},
      {"limits.files", [](C& c, V v) { c.limits.files = static_cast<uint64_t>(parse_int(v, 8, 1'000'000)); }},
      {"isolation.namespaces", [](C& c, V v) { enable_namespaces(c.isolation, split_words(v)); }},
      {"isolation.hostname", [](C& c, V v) { c.isolation.hostname = v; }},
      {"isolation.rootfs", [](C& c, V v) { c.isolation.rootfs = v; }},
      {"isolation.harden", [](C& c, V v) { c.isolation.harden = parse_bool(v); }},
  };
  return table;
}

}  // namespace

ServiceConfig parse_service(const std::string& text, const std::string& file, const std::string& name) {
  ServiceConfig config;
  config.name = name;
  std::istringstream in(text);
  std::string raw, section = "service";
  int number = 0;
  auto fail = [&](const std::string& why) {
    throw std::runtime_error(file + ":" + std::to_string(number) + ": " + why);
  };
  while (std::getline(in, raw)) {
    ++number;
    std::string_view line = trim(raw);
    if (line.empty() || line[0] == '#') continue;
    if (line[0] == '[') {
      if (line.back() != ']') fail("missing ] after section name");
      section = trim(line.substr(1, line.size() - 2));
      continue;
    }
    size_t eq = line.find('=');
    if (eq == std::string_view::npos) fail("expected 'key = value'");
    std::string key = section + "." + std::string(trim(line.substr(0, eq)));
    auto it = setters().find(key);
    if (it == setters().end()) fail("unknown setting '" + key + "'");
    try {
      it->second(config, trim(line.substr(eq + 1)));
    } catch (const std::invalid_argument& e) {
      fail(e.what());
    }
  }
  try {
    finish(config);
  } catch (const std::invalid_argument& e) {
    throw std::runtime_error(file + ": " + e.what());
  }
  return config;
}

std::map<std::string, ServiceConfig> load_services(const std::string& directory) {
  std::map<std::string, ServiceConfig> out;
  std::error_code ec;
  for (auto& entry : std::filesystem::directory_iterator(directory, ec)) {
    if (entry.path().extension() != ".conf") continue;
    auto text = read_file(entry.path());
    if (!text) throw std::runtime_error("cannot read " + entry.path().string());
    std::string name = entry.path().stem();
    out[name] = parse_service(*text, entry.path(), name);
  }
  if (ec) throw std::runtime_error("cannot open service directory " + directory + ": " + ec.message());
  return out;
}

ServiceConfig service_from_json(const Json& r) {
  ServiceConfig c;
  c.name = r["name"].str();
  c.command = r["command"].string_list();
  if (c.command.empty()) c.command = split_command(r["command_line"].str());
  c.directory = r["directory"].str();
  c.user = r["user"].str();
  c.env = r["env"].string_list();
  c.restart.policy = parse_policy(r["restart"].str("never"));
  if (auto s = r["memory"].str(); !s.empty()) c.limits.memory = parse_size(s);
  if (auto s = r["cpu"].str(); !s.empty()) c.limits.cpu = parse_cpu(s);
  if (auto s = r["pids"].str(); !s.empty()) c.limits.pids = static_cast<int>(parse_int(s, 1, 1'000'000));
  if (auto s = r["nice"].str(); !s.empty()) c.nice = static_cast<int>(parse_int(s, -20, 19));
  if (r["isolate"].boolean()) {
    enable_namespaces(c.isolation, {"all"});
    c.isolation.harden = true;
    c.isolation.hostname = c.name;
  }
  if (auto s = r["hostname"].str(); !s.empty()) c.isolation.hostname = s;
  c.isolation.rootfs = r["rootfs"].str();
  finish(c);
  return c;
}

std::string describe(const Isolation& iso) {
  std::vector<std::string> parts;
  for (auto [on, name] : {std::pair{iso.pid, "pid"}, {iso.mount, "mount"}, {iso.uts, "uts"}, {iso.ipc, "ipc"},
                          {iso.net, "net"}, {iso.user, "user"}, {iso.harden, "hardened"}})
    if (on) parts.emplace_back(name);
  return join(parts, " ");
}

}  // namespace nexus
