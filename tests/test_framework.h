#pragma once

#include <cstdio>
#include <exception>
#include <functional>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

namespace titan_test {

struct TestCase {
  std::string name;
  std::function<void()> function;
};

std::vector<TestCase>& TestRegistry();
int RegisterTest(const char* name, std::function<void()> function);

class TestFailure : public std::exception {
 public:
  explicit TestFailure(std::string message) : message_(std::move(message)) {}
  const char* what() const noexcept override { return message_.c_str(); }

 private:
  std::string message_;
};

[[noreturn]] inline void Fail(const std::string& message) {
  throw TestFailure(message);
}

std::string FormatLocation(const char* file, int line);

template <typename T>
auto ToStringForAssertImpl(const T& value, int)
    -> decltype(std::declval<std::ostringstream&>() << value, std::string{}) {
  std::ostringstream stream;
  stream << value;
  return stream.str();
}

template <typename T>
std::string ToStringForAssertImpl(const T&, long) {
  return "<unprintable-value>";
}

template <typename T>
std::string ToStringForAssert(const T& value) {
  return ToStringForAssertImpl(value, 0);
}

}  // namespace titan_test

#define TITAN_TEST_CONCAT_INNER(a, b) a##b
#define TITAN_TEST_CONCAT(a, b) TITAN_TEST_CONCAT_INNER(a, b)

#define TEST(test_name)                                                       \
  static void TITAN_TEST_CONCAT(TitanTestBody_, test_name)();                 \
  static int TITAN_TEST_CONCAT(TitanTestReg_, test_name) =                    \
      titan_test::RegisterTest(#test_name,                                    \
                               &TITAN_TEST_CONCAT(TitanTestBody_, test_name));\
  static void TITAN_TEST_CONCAT(TitanTestBody_, test_name)()

#define TITAN_ASSERT_IMPL(condition, expression_text)                          \
  do {                                                                         \
    if (!(condition)) {                                                        \
      titan_test::Fail(std::string(__FILE__) + ":" +                          \
                       std::to_string(__LINE__) + ": assertion failed: " +     \
                       expression_text);                                        \
    }                                                                          \
  } while (0)

#define ASSERT_TRUE(condition) TITAN_ASSERT_IMPL((condition), #condition)
#define ASSERT_FALSE(condition) TITAN_ASSERT_IMPL(!(condition), "!" #condition)

#define ASSERT_EQ(actual, expected)                                           \
  do {                                                                         \
    auto titan_assert_actual = (actual);                                       \
    auto titan_assert_expected = (expected);                                   \
    if (!(titan_assert_actual == titan_assert_expected)) {                     \
      std::ostringstream titan_assert_stream;                                  \
      titan_assert_stream << __FILE__ << ":" << __LINE__                       \
                          << ": ASSERT_EQ failed: " #actual " = "              \
                          << titan_test::ToStringForAssert(                     \
                                 titan_assert_actual)                          \
                          << ", " #expected " = "                              \
                          << titan_test::ToStringForAssert(                     \
                                 titan_assert_expected);                       \
      titan_test::Fail(titan_assert_stream.str());                             \
    }                                                                          \
  } while (0)

#define ASSERT_NE(actual, expected)                                           \
  do {                                                                         \
    auto titan_assert_actual = (actual);                                       \
    auto titan_assert_expected = (expected);                                   \
    if (titan_assert_actual == titan_assert_expected) {                        \
      std::ostringstream titan_assert_stream;                                  \
      titan_assert_stream << __FILE__ << ":" << __LINE__                       \
                          << ": ASSERT_NE failed: " #actual " == "            \
                          << titan_test::ToStringForAssert(                     \
                                 titan_assert_actual);                         \
      titan_test::Fail(titan_assert_stream.str());                             \
    }                                                                          \
  } while (0)

#define ASSERT_STATUS_OK(status)                                               \
  do {                                                                         \
    const titan::Status& titan_assert_status = (status);                       \
    if (!titan_assert_status.ok()) {                                           \
      titan_test::Fail(std::string(__FILE__) + ":" +                          \
                       std::to_string(__LINE__) +                              \
                       ": expected OK but got " +                              \
                       titan_assert_status.ToString());                        \
    }                                                                          \
  } while (0)
