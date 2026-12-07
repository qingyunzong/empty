#include "gv_test.hpp"

int main() {
  int passed = 0;
  int failed = 0;
  for (const gvtest::TestCase& test : gvtest::registry()) {
    try {
      test.fn();
      ++passed;
      std::printf("[PASS] %s\n", test.name.c_str());
    } catch (const gvtest::CheckFailure& e) {
      ++failed;
      std::printf("[FAIL] %s\n       %s\n", test.name.c_str(), e.what());
    } catch (const std::exception& e) {
      ++failed;
      std::printf("[ERROR] %s\n        unexpected exception: %s\n",
                  test.name.c_str(), e.what());
    } catch (...) {
      ++failed;
      std::printf("[ERROR] %s\n        unknown exception\n",
                  test.name.c_str());
    }
  }
  std::printf("\n%d tests passed, %d failed\n", passed, failed);
  return failed == 0 ? 0 : 1;
}
