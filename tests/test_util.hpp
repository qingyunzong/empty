#ifndef DHT_TEST_UTIL_HPP
#define DHT_TEST_UTIL_HPP

#include <cstdio>
#include <cstdlib>
#include <exception>
#include <functional>
#include <stdexcept>
#include <string>
#include <vector>

namespace dht_test {

struct TestCase {
  std::string name;
  std::function<void()> fn;
};

inline std::vector<TestCase>& registry() {
  static std::vector<TestCase> cases;
  return cases;
}

struct Registrar {
  Registrar(const std::string& name, std::function<void()> fn) {
    registry().push_back(TestCase{name, std::move(fn)});
  }
};

inline int run_all() {
  int failures = 0;
  for (const TestCase& test : registry()) {
    try {
      test.fn();
      std::printf("[ PASS ] %s\n", test.name.c_str());
    } catch (const std::exception& ex) {
      ++failures;
      std::printf("[ FAIL ] %s: %s\n", test.name.c_str(), ex.what());
    } catch (...) {
      ++failures;
      std::printf("[ FAIL ] %s: unknown exception\n", test.name.c_str());
    }
  }
  std::printf("\n%zu tests, %d failure(s)\n", registry().size(), failures);
  return failures == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}

}  // namespace dht_test

#define DHT_TEST(name)                                                    \
  static void name();                                                     \
  static ::dht_test::Registrar registrar_##name(#name, name);            \
  static void name()

#define DHT_REQUIRE(condition)                                            \
  do {                                                                    \
    if (!(condition)) {                                                   \
      throw std::runtime_error(std::string("require failed: ") + #condition + \
                               " at " __FILE__ ":" +                      \
                               std::to_string(__LINE__));                 \
    }                                                                     \
  } while (0)

#define DHT_REQUIRE_EQ(actual, expected)                                  \
  do {                                                                    \
    auto actual_value = (actual);                                         \
    auto expected_value = (expected);                                     \
    if (!(actual_value == expected_value)) {                              \
      throw std::runtime_error(                                           \
          std::string("require eq failed: ") + #actual + " == " +        \
          #expected + " at " __FILE__ ":" + std::to_string(__LINE__));   \
    }                                                                     \
  } while (0)

#define DHT_REQUIRE_STATUS(actual, expected)                              \
  DHT_REQUIRE((actual) == (expected))

#define DHT_TEST_MAIN()                                                   \
  int main() { return ::dht_test::run_all(); }

#endif  // DHT_TEST_UTIL_HPP
