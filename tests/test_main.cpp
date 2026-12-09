#include <cstdio>
#include <exception>

#include "test_registry.hpp"

int main() {
  try {
    std::size_t passed = 0;
    for (const objverify::test::TestCase& test_case :
         objverify::test::Registry::instance().cases()) {
      test_case.function();
      ++passed;
      std::printf("[ PASS ] %s\n", test_case.name);
    }
    std::printf("%zu test(s) passed\n", passed);
  } catch (const std::exception& exception) {
    std::fprintf(stderr, "[ FAIL ] %s\n", exception.what());
    return 1;
  }
  return 0;
}
