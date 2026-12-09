#ifndef OBJVERIFY_TEST_REGISTRY_HPP
#define OBJVERIFY_TEST_REGISTRY_HPP

#include <cstdio>
#include <functional>
#include <stdexcept>
#include <string>
#include <vector>

namespace objverify::test {

struct TestCase {
  const char* name;
  std::function<void()> function;
};

class Registry {
 public:
  static Registry& instance() {
    static Registry registry;
    return registry;
  }

  void add(const char* name, std::function<void()> function) {
    cases_.push_back(TestCase{name, std::move(function)});
  }

  [[nodiscard]] const std::vector<TestCase>& cases() const noexcept {
    return cases_;
  }

 private:
  std::vector<TestCase> cases_;
};

struct Registrar {
  Registrar(const char* name, std::function<void()> function) {
    Registry::instance().add(name, std::move(function));
  }
};

inline void require_true(bool condition, const char* expression,
                         const char* file, int line) {
  if (!condition) {
    throw std::runtime_error(std::string("assertion failed: ") + expression +
                             " at " + file + ":" + std::to_string(line));
  }
}

}  // namespace objverify::test

#define REQUIRE(expression)                                                  \
  ::objverify::test::require_true(static_cast<bool>(expression), #expression, \
                                  __FILE__, __LINE__)

#define TEST_CASE(name)                                                      \
  static void name();                                                        \
  static const ::objverify::test::Registrar registrar_##name(#name, name);   \
  static void name()

#endif  // OBJVERIFY_TEST_REGISTRY_HPP
