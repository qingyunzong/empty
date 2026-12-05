#pragma once

#include <cstdio>
#include <exception>
#include <functional>
#include <sstream>
#include <string>
#include <vector>

namespace srtp_test {

struct TestCase {
  const char* name;
  std::function<void()> fn;
};

inline std::vector<TestCase>& testCases() {
  static std::vector<TestCase> cases;
  return cases;
}

inline int registerCase(const char* name, std::function<void()> fn) {
  testCases().push_back(TestCase{name, std::move(fn)});
  return 0;
}

class TestFailure : public std::exception {
public:
  explicit TestFailure(std::string message) : message_(std::move(message)) {}
  const char* what() const noexcept override { return message_.c_str(); }

private:
  std::string message_;
};

inline void fail(const std::string& message) {
  throw TestFailure(message);
}

template <typename T>
std::string toString(const T& value) {
  std::ostringstream stream;
  stream << value;
  return stream.str();
}

}  // namespace srtp_test

#define SRTP_TEST_CONCAT_IMPL(a, b) a##b
#define SRTP_TEST_CONCAT(a, b) SRTP_TEST_CONCAT_IMPL(a, b)

#define TEST_CASE(name)                                                         \
  static void SRTP_TEST_CONCAT(srtp_test_body_, __LINE__)();                    \
  static const int SRTP_TEST_CONCAT(srtp_test_reg_, __LINE__) =                \
      ::srtp_test::registerCase(name,                                          \
                                 &SRTP_TEST_CONCAT(srtp_test_body_, __LINE__)); \
  static void SRTP_TEST_CONCAT(srtp_test_body_, __LINE__)()

#define CHECK(condition)                                                        \
  do {                                                                          \
    if (!(condition)) {                                                        \
      ::srtp_test::fail(std::string(__FILE__) + ":" +                          \
                         std::to_string(__LINE__) + ": CHECK failed: " #condition); \
    }                                                                           \
  } while (0)

#define CHECK_EQ(actual, expected)                                              \
  do {                                                                          \
    const auto srtp_check_actual_ = (actual);                                   \
    const auto srtp_check_expected_ = (expected);                               \
    if (!(srtp_check_actual_ == srtp_check_expected_)) {                       \
      std::ostringstream srtp_check_stream_;                                   \
      srtp_check_stream_ << __FILE__ << ":" << __LINE__                       \
                         << ": CHECK_EQ failed: " #actual " == " #expected      \
                         << " (actual="                                         \
                         << ::srtp_test::toString(srtp_check_actual_)           \
                         << ", expected="                                       \
                         << ::srtp_test::toString(srtp_check_expected_) << ")"; \
      ::srtp_test::fail(srtp_check_stream_.str());                             \
    }                                                                           \
  } while (0)

#define CHECK_STATUS(actual, expected)                                          \
  do {                                                                          \
    const ::srtp::SrtpStatus srtp_status_actual_ = (actual);                   \
    if (srtp_status_actual_ != expected) {                                      \
      ::srtp_test::fail(std::string(__FILE__) + ":" +                          \
                         std::to_string(__LINE__) +                             \
                         ": status mismatch: " #actual " == " #expected " (got " \
                         + std::string(::srtp::statusName(srtp_status_actual_)) \
                         + ")");                                                \
    }                                                                           \
  } while (0)
