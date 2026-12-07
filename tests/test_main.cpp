#include "test_framework.hpp"

#include <cstdio>

namespace test {

std::vector<TestCase>& registry() {
    static std::vector<TestCase> tests;
    return tests;
}

namespace {

std::size_t g_failures = 0;

}  // namespace

void recordFailure(const char* file, int line, const std::string& message) {
    ++g_failures;
    std::fprintf(stderr, "    FAIL %s:%d: %s\n", file, line, message.c_str());
}

std::size_t failureCount() {
    return g_failures;
}

bool registerTest(const char* name, TestFunction function) {
    registry().push_back(TestCase{name, function});
    return true;
}

}  // namespace test

int main() {
    std::size_t passed = 0;
    std::size_t failed = 0;

    for (const test::TestCase& test : test::registry()) {
        const std::size_t before = test::failureCount();
        std::printf("[ RUN  ] %s\n", test.name);
        test.function();
        const std::size_t after = test::failureCount();
        if (after == before) {
            ++passed;
            std::printf("[ PASS ] %s\n", test.name);
        } else {
            ++failed;
            std::printf("[ FAIL ] %s (%zu check(s) failed)\n", test.name, after - before);
        }
    }

    std::printf("\n%zu passed, %zu failed, %zu checks failed\n",
                passed, failed, test::failureCount());
    return failed == 0 ? 0 : 1;
}
