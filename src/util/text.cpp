#include "util/text.hpp"

#include <signal.h>
#include <time.h>

#include <array>
#include <cctype>
#include <charconv>
#include <cstdio>
#include <cstring>
#include <stdexcept>
#include <utility>

namespace nexus {

std::string_view trim(std::string_view s) {
  while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) s.remove_prefix(1);
  while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.remove_suffix(1);
  return s;
}

std::vector<std::string> split(std::string_view s, char sep) {
  std::vector<std::string> out;
  while (!s.empty()) {
    size_t at = s.find(sep);
    std::string_view piece = trim(s.substr(0, at));
    if (!piece.empty()) out.emplace_back(piece);
    if (at == std::string_view::npos) break;
    s.remove_prefix(at + 1);
  }
  return out;
}

std::vector<std::string> split_words(std::string_view s) {
  std::vector<std::string> out;
  std::string word;
  for (char c : s) {
    if (std::isspace(static_cast<unsigned char>(c))) {
      if (!word.empty()) out.push_back(std::exchange(word, {}));
    } else {
      word += c;
    }
  }
  if (!word.empty()) out.push_back(word);
  return out;
}

std::vector<std::string> split_command(std::string_view s) {
  std::vector<std::string> out;
  std::string word;
  bool in_word = false;
  char quote = 0;
  for (size_t i = 0; i < s.size(); ++i) {
    char c = s[i];
    if (quote) {
      if (c == quote) {
        quote = 0;
      } else if (c == '\\' && quote == '"' && i + 1 < s.size()) {
        word += s[++i];
      } else {
        word += c;
      }
    } else if (c == '\'' || c == '"') {
      quote = c;
      in_word = true;  // so that '' yields an empty argument
    } else if (c == '\\' && i + 1 < s.size()) {
      word += s[++i];
      in_word = true;
    } else if (std::isspace(static_cast<unsigned char>(c))) {
      if (in_word) out.push_back(std::exchange(word, {}));
      in_word = false;
    } else {
      word += c;
      in_word = true;
    }
  }
  if (quote) throw std::invalid_argument("unclosed quote in command");
  if (in_word) out.push_back(word);
  return out;
}

std::string join(const std::vector<std::string>& parts, std::string_view sep) {
  std::string out;
  for (const auto& p : parts) {
    if (!out.empty()) out += sep;
    out += p;
  }
  return out;
}

namespace {

// Reads a leading non-negative number and leaves the unit suffix in `s`.
double take_number(std::string_view& s, const char* kind) {
  std::string original(s);
  s = trim(s);
  double value = 0;
  auto [end, ec] = std::from_chars(s.data(), s.data() + s.size(), value);
  if (ec != std::errc{} || !(value >= 0) || value > 1e15)
    throw std::invalid_argument("'" + original + "' is not a valid " + kind);
  s.remove_prefix(static_cast<size_t>(end - s.data()));
  s = trim(s);
  return value;
}

}  // namespace

uint64_t parse_size(std::string_view s) {
  std::string original(s);
  double value = take_number(s, "size");
  double unit = 1;
  if (!s.empty()) {
    switch (std::toupper(static_cast<unsigned char>(s[0]))) {
      case 'B': unit = 1; break;
      case 'K': unit = 1024.0; break;
      case 'M': unit = 1024.0 * 1024; break;
      case 'G': unit = 1024.0 * 1024 * 1024; break;
      default: unit = 0;
    }
    std::string_view rest = s.substr(1);
    if (unit == 0 || !(rest.empty() || rest == "B" || rest == "iB"))
      throw std::invalid_argument("'" + original + "' is not a valid size (try 64M or 1G)");
  }
  return static_cast<uint64_t>(value * unit);
}

Millis parse_duration(std::string_view s) {
  std::string original(s);
  double value = take_number(s, "duration");
  double unit = 0;
  if (s.empty() || s == "s") unit = 1000;
  else if (s == "ms") unit = 1;
  else if (s == "m" || s == "min") unit = 60'000;
  else if (s == "h") unit = 3'600'000;
  else throw std::invalid_argument("'" + original + "' is not a valid duration (try 250ms, 5s or 2m)");
  return Millis(static_cast<int64_t>(value * unit));
}

double parse_cpu(std::string_view s) {
  std::string original(s);
  double value = take_number(s, "CPU limit");
  if (s == "%") value /= 100;
  else if (!s.empty()) throw std::invalid_argument("'" + original + "' is not a valid CPU limit (try 50% or 2)");
  return value;
}

long parse_int(std::string_view s, long min, long max) {
  s = trim(s);
  long value = 0;
  auto [end, ec] = std::from_chars(s.data(), s.data() + s.size(), value);
  if (ec != std::errc{} || end != s.data() + s.size() || value < min || value > max)
    throw std::invalid_argument("'" + std::string(s) + "' must be a whole number from " +
                                std::to_string(min) + " to " + std::to_string(max));
  return value;
}

bool parse_bool(std::string_view s) {
  if (s == "yes" || s == "true" || s == "on" || s == "1") return true;
  if (s == "no" || s == "false" || s == "off" || s == "0") return false;
  throw std::invalid_argument("'" + std::string(s) + "' must be yes or no");
}

namespace {
constexpr std::array<std::pair<const char*, int>, 14> kSignals{{
    {"HUP", SIGHUP}, {"INT", SIGINT}, {"QUIT", SIGQUIT}, {"ILL", SIGILL}, {"ABRT", SIGABRT},
    {"BUS", SIGBUS}, {"FPE", SIGFPE}, {"KILL", SIGKILL}, {"USR1", SIGUSR1}, {"SEGV", SIGSEGV},
    {"USR2", SIGUSR2}, {"PIPE", SIGPIPE}, {"ALRM", SIGALRM}, {"TERM", SIGTERM},
}};
}  // namespace

int parse_signal(std::string_view s) {
  std::string_view name = s.starts_with("SIG") ? s.substr(3) : s;
  for (auto& [known, number] : kSignals)
    if (name == known) return number;
  if (!s.empty() && std::isdigit(static_cast<unsigned char>(s[0])))
    return static_cast<int>(parse_int(s, 1, 64));
  throw std::invalid_argument("unknown signal '" + std::string(s) + "'");
}

std::string signal_name(int signal) {
  for (auto& [name, number] : kSignals)
    if (signal == number) return std::string("SIG") + name;
  return "signal " + std::to_string(signal);
}

std::string format_size(uint64_t bytes) {
  const char* units = "BKMGT";
  double value = static_cast<double>(bytes);
  while (value >= 1024 && units[1]) {
    value /= 1024;
    ++units;
  }
  char buf[32];
  if (*units == 'B') std::snprintf(buf, sizeof buf, "%.0f B", value);
  else std::snprintf(buf, sizeof buf, value >= 100 ? "%.0f %cB" : "%.1f %cB", value, *units);
  return buf;
}

std::string format_duration(Millis d) {
  long long s = d.count() / 1000;
  char buf[48];
  if (d.count() < 0) return "-";
  if (s < 60) std::snprintf(buf, sizeof buf, "%llds", s);
  else if (s < 3600 && s % 60 == 0) std::snprintf(buf, sizeof buf, "%lldm", s / 60);
  else if (s < 3600) std::snprintf(buf, sizeof buf, "%lldm%02llds", s / 60, s % 60);
  else if (s < 86400) std::snprintf(buf, sizeof buf, "%lldh%02lldm", s / 3600, s / 60 % 60);
  else std::snprintf(buf, sizeof buf, "%lldd%02lldh", s / 86400, s / 3600 % 24);
  return buf;
}

std::string format_time(int64_t wall_ms, bool with_date) {
  time_t seconds = static_cast<time_t>(wall_ms / 1000);
  tm local{};
  ::localtime_r(&seconds, &local);
  char stamp[32], out[48];
  std::strftime(stamp, sizeof stamp, with_date ? "%Y-%m-%d %H:%M:%S" : "%H:%M:%S", &local);
  std::snprintf(out, sizeof out, "%s.%03d", stamp, static_cast<int>(wall_ms % 1000));
  return out;
}

}  // namespace nexus
