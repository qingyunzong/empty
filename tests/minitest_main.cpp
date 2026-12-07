#include "minitest.hpp"

#include <cstdlib>

namespace minitest {

std::vector<TestCase>& registry() {
    static std::vector<TestCase> cases;
    return cases;
}

int register_case(const char* name, std::function<void()> fn) {
    registry().push_back(TestCase{name, std::move(fn)});
    return 0;
}

}  // namespace minitest

int main() {
    int failures = 0;
    int passed = 0;
    for (const auto& test_case : minitest::registry()) {
        try {
            test_case.run();
            ++passed;
            std::cout << "[ PASS ] " << test_case.name << '\n';
        } catch (const std::exception& error) {
            ++failures;
            std::cout << "[ FAIL ] " << test_case.name << "\n         "
                      << error.what() << '\n';
        }
    }
    std::cout << "\n========================================\n";
    std::cout << "dm-snapshot tests: " << passed << " passed, " << failures
              << " failed, " << minitest::registry().size() << " total\n";
    return failures == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
