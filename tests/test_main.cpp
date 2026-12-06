#include <cstring>
#include <iostream>
#include <string>
#include <utility>

#include "test_framework.h"

namespace titan_test {

std::vector<TestCase>& TestRegistry() {
  static std::vector<TestCase> registry;
  return registry;
}

int RegisterTest(const char* name, std::function<void()> function) {
  TestRegistry().push_back(TestCase{name, std::move(function)});
  return 0;
}

}  // namespace titan_test

int main(int argc, char** argv) {
  std::string filter;
  for (int i = 1; i < argc; ++i) {
    if (std::strcmp(argv[i], "--filter") == 0 && i + 1 < argc) {
      filter = argv[++i];
    } else if (std::strncmp(argv[i], "--filter=", 9) == 0) {
      filter = argv[i] + 9;
    }
  }

  int passed = 0;
  int failed = 0;
  for (const titan_test::TestCase& test : titan_test::TestRegistry()) {
    if (!filter.empty() && test.name.find(filter) == std::string::npos) {
      continue;
    }
    std::cout << "[ RUN      ] " << test.name << '\n';
    try {
      test.function();
      std::cout << "[       OK ] " << test.name << '\n';
      ++passed;
    } catch (const titan_test::TestFailure& failure) {
      std::cout << "[  FAILED  ] " << test.name << ": " << failure.what()
                << '\n';
      ++failed;
    } catch (const std::exception& exception) {
      std::cout << "[  FAILED  ] " << test.name << ": unexpected exception: "
                << exception.what() << '\n';
      ++failed;
    }
  }

  std::cout << "\n=== Titan unit tests: " << passed << " passed, " << failed
            << " failed ===\n";
  return failed == 0 ? 0 : 1;
}
