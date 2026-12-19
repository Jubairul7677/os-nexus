// A minimal JSON value, used as the message format between client and daemon and for
// `--json` output. Numbers are doubles, which is exact for every integer we send.
#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

namespace nexus {

class Json {
 public:
  using Array = std::vector<Json>;
  using Object = std::vector<std::pair<std::string, Json>>;  // keeps insertion order

  Json() = default;
  Json(bool b) : value_(b) {}
  template <typename T>
    requires(std::is_arithmetic_v<T> && !std::is_same_v<T, bool>)
  Json(T n) : value_(static_cast<double>(n)) {}
  Json(const char* s) : value_(std::string(s)) {}
  Json(std::string s) : value_(std::move(s)) {}
  Json(Array a) : value_(std::move(a)) {}
  Json(Object o) : value_(std::move(o)) {}

  static Json object(std::initializer_list<std::pair<std::string, Json>> fields) {
    return Json(Object(fields));
  }
  static Json array() { return Json(Array{}); }
  static Json strings(const std::vector<std::string>& items);

  // Reading never throws: a missing field or wrong type yields null / the fallback,
  // so a malformed request becomes an error reply instead of a crash.
  const Json& operator[](std::string_view key) const;
  bool is_null() const { return std::holds_alternative<std::monostate>(value_); }
  bool is_object() const { return std::holds_alternative<Object>(value_); }
  std::string str(std::string fallback = "") const;
  double num(double fallback = 0) const;
  int64_t integer(int64_t fallback = 0) const;
  bool boolean(bool fallback = false) const;
  const Array& items() const;
  std::vector<std::string> string_list() const;

  Json& set(std::string key, Json value);  // turns null into an object
  Json& push(Json value);                  // turns null into an array

  std::string dump() const;
  static Json parse(std::string_view text);  // throws std::runtime_error

 private:
  void write(std::string& out) const;
  std::variant<std::monostate, bool, double, std::string, Array, Object> value_;
};

}  // namespace nexus
