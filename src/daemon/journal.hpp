// The list of things that happened: kept in memory for the dashboard, appended to
// events.log, and handed to every subscriber as it happens.
#pragma once

#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <string>

#include "core/log_writer.hpp"
#include "util/json.hpp"

namespace nexus {

enum class Level { Info, Good, Warning, Error };

struct Event {
  int64_t time_ms = 0;
  Level level = Level::Info;
  std::string source;  // service name, or the part of the daemon it came from
  std::string text;
};
Json to_json(const Event& event);

class Journal {
 public:
  using Listener = std::function<void(const Event&)>;

  explicit Journal(LogWriter& log) : log_(log) {}

  void add(Level level, std::string source, std::string text);
  int subscribe(Listener listener);
  void unsubscribe(int id);
  Json recent(size_t count) const;

 private:
  static constexpr size_t kKept = 500;
  LogWriter& log_;
  std::deque<Event> events_;
  std::map<int, Listener> listeners_;
  int next_id_ = 1;
};

}  // namespace nexus
