#include "daemon/journal.hpp"

#include "util/sys.hpp"
#include "util/text.hpp"

namespace nexus {

namespace {
const char* level_name(Level level) {
  switch (level) {
    case Level::Info: return "info";
    case Level::Good: return "good";
    case Level::Warning: return "warning";
    case Level::Error: return "error";
  }
  return "info";
}
}  // namespace

Json to_json(const Event& e) {
  return Json::object({{"time", e.time_ms}, {"level", level_name(e.level)}, {"source", e.source}, {"text", e.text}});
}

void Journal::add(Level level, std::string source, std::string text) {
  Event event{wall_ms(), level, std::move(source), std::move(text)};
  log_.write("events.log", format_time(event.time_ms, true) + " " + level_name(level) + " " + event.source + ": " + event.text);
  events_.push_back(event);
  if (events_.size() > kKept) events_.pop_front();
  // Copy, because a listener may unsubscribe while we iterate.
  auto listeners = listeners_;
  for (auto& [id, listener] : listeners) listener(event);
}

int Journal::subscribe(Listener listener) {
  listeners_[next_id_] = std::move(listener);
  return next_id_++;
}

void Journal::unsubscribe(int id) { listeners_.erase(id); }

Json Journal::recent(size_t count) const {
  Json out = Json::array();
  for (size_t i = events_.size() > count ? events_.size() - count : 0; i < events_.size(); ++i) out.push(to_json(events_[i]));
  return out;
}

}  // namespace nexus
