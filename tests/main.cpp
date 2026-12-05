#include <cstdio>
#include <string>

#include "test_framework.hpp"

int main() {
  int passed = 0;
  int failed = 0;
  for (const srtp_test::TestCase& test : srtp_test::testCases()) {
    try {
      test.fn();
      ++passed;
      std::printf("[PASS] %s\n", test.name);
    } catch (const srtp_test::TestFailure& failure) {
      ++failed;
      std::printf("[FAIL] %s\n       %s\n", test.name, failure.what());
    } catch (const std::exception& exception) {
      ++failed;
      std::printf("[ERROR] %s\n        unexpected exception: %s\n", test.name,
                 exception.what());
    }
  }
  std::printf("\n%d test(s) passed, %d failed\n", passed, failed);
  return failed == 0 ? 0 : 1;
}
