#pragma once

#include <cstdio>
#include <cstdlib>
#include <string>
#include <type_traits>

namespace atomwal::test {

inline int& failure_count() {
  static int count = 0;
  return count;
}

inline int& check_count() {
  static int count = 0;
  return count;
}

inline void report_check_failure(const char* file, int line, const std::string& detail) {
  ++failure_count();
  std::fprintf(stderr, "  [CHECK FAILED] %s:%d: %s\n", file, line, detail.c_str());
}

inline int finish_suite(const char* suite) {
  const int failures = failure_count();
  const int checks = check_count();
  if (failures == 0) {
    std::printf("[%s] PASSED (%d checks)\n", suite, checks);
    return 0;
  }
  std::printf("[%s] FAILED (%d failures out of %d checks)\n", suite, failures, checks);
  return 1;
}

}  // namespace atomwal::test

namespace atomwal::test::detail {

template <typename T>
inline std::string display_value(const T& value) {
  if constexpr (std::is_integral_v<T> || std::is_enum_v<T>) {
    return std::to_string(static_cast<long long>(value));
  } else {
    return "<non-numeric>";
  }
}

}  // namespace atomwal::test::detail

#define AW_CHECK(cond)                                                                 \
  do {                                                                                 \
    ++::atomwal::test::check_count();                                                  \
    if (!(cond)) {                                                                     \
      ::atomwal::test::report_check_failure(__FILE__, __LINE__, #cond);                \
    }                                                                                  \
  } while (0)

#define AW_CHECK_EQ(actual, expected)                                                  \
  do {                                                                                 \
    ++::atomwal::test::check_count();                                                  \
    const auto aw_actual_ = (actual);                                                  \
    const auto aw_expected_ = (expected);                                              \
    if (!(aw_actual_ == aw_expected_)) {                                               \
      char aw_detail_[256];                                                            \
      std::snprintf(aw_detail_, sizeof(aw_detail_),                                   \
                     "%s == %s  (actual=%s expected=%s)", #actual, #expected,         \
                     ::atomwal::test::detail::display_value(aw_actual_).c_str(),        \
                     ::atomwal::test::detail::display_value(aw_expected_).c_str());     \
      ::atomwal::test::report_check_failure(__FILE__, __LINE__, aw_detail_);           \
    }                                                                                  \
  } while (0)

#define AW_CHECK_TRUE(cond) AW_CHECK(cond)
