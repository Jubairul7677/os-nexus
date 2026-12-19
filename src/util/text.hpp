// String helpers: splitting, and parsing or printing sizes and durations.
#pragma once

#include <chrono>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace nexus {

using Millis = std::chrono::milliseconds;

std::string_view trim(std::string_view s);
std::vector<std::string> split(std::string_view s, char sep);  // skips empty pieces
std::vector<std::string> split_words(std::string_view s);      // on any whitespace

// Splits a command the way a shell would ('a b' and "a b" stay together), without
// expanding variables or globs. Throws std::invalid_argument on an unclosed quote.
std::vector<std::string> split_command(std::string_view s);
std::string join(const std::vector<std::string>& parts, std::string_view sep);

// All of these throw std::invalid_argument with a readable message on bad input.
uint64_t parse_size(std::string_view s);     // "64M", "1.5G", "4096"
Millis parse_duration(std::string_view s);   // "250ms", "5s", "2m"; a bare number is seconds
double parse_cpu(std::string_view s);        // "50%" -> 0.5, "2" -> 2 CPUs
long parse_int(std::string_view s, long min, long max);
bool parse_bool(std::string_view s);
int parse_signal(std::string_view s);        // "TERM", "SIGTERM" or "15"

std::string signal_name(int signal);         // 9 -> "SIGKILL"
std::string format_size(uint64_t bytes);     // 67108864 -> "64.0 MB"
std::string format_duration(Millis d);       // 3723000ms -> "1h02m"
std::string format_time(int64_t wall_ms, bool with_date);

}  // namespace nexus
