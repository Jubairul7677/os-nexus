// A tiny test framework: TEST(name) { CHECK(condition); CHECK_EQ(a, b); }
#pragma once

#include <functional>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

struct TestCase {
  std::string name;
  std::function<void()> run;
};
inline std::vector<TestCase>& all_tests() {
  static std::vector<TestCase> tests;
  return tests;
}
inline int& failures() {
  static int count = 0;
  return count;
}
struct Register {
  Register(std::string name, std::function<void()> run) { all_tests().push_back({std::move(name), std::move(run)}); }
};

#define TEST(name)                                   \
  static void test_##name();                         \
  static const Register register_##name(#name, test_##name); \
  static void test_##name()

#define CHECK(condition)                                                                          \
  do {                                                                                            \
    if (!(condition)) {                                                                           \
      ++failures();                                                                               \
      std::cerr << "  " << __FILE__ << ":" << __LINE__ << ": expected " << #condition << "\n";    \
    }                                                                                             \
  } while (0)

#define CHECK_EQ(actual, expected)                                                                \
  do {                                                                                            \
    auto a_ = (actual);                                                                           \
    decltype(a_) e_ = (expected);                                                                 \
    if (!(a_ == e_)) {                                                                            \
      ++failures();                                                                               \
      std::cerr << "  " << __FILE__ << ":" << __LINE__ << ": " << #actual << " is " << a_ << ", expected " << e_ << "\n"; \
    }                                                                                             \
  } while (0)

#define CHECK_THROWS(expression, part_of_message)                                                 \
  do {                                                                                            \
    std::string message_ = "(nothing was thrown)";                                                \
    try {                                                                                         \
      (void)(expression);                                                                         \
    } catch (const std::exception& e) {                                                           \
      message_ = e.what();                                                                        \
    }                                                                                             \
    if (message_.find(part_of_message) == std::string::npos) {                                    \
      ++failures();                                                                               \
      std::cerr << "  " << __FILE__ << ":" << __LINE__ << ": " << #expression << " gave: " << message_ << "\n"; \
    }                                                                                             \
  } while (0)
