#include "test_framework.hpp"

#include <vector>

namespace sixlowpan::test {

namespace {

struct Suite {
    const char* name;
    void (*fn)();
};

std::vector<Suite>& suites() {
    static std::vector<Suite> registry;
    return registry;
}

}  // namespace

Registry& Registry::instance() {
    static Registry registry;
    return registry;
}

void Registry::report(bool condition, const char* expression, const char* file,
                      int line) {
    ++checks;
    if (!condition) {
        ++failures;
        std::printf("  FAIL [%s] %s:%d: %s\n", currentTest, file, line,
                    expression);
    }
}

int Registry::run(void (*suitesFn)(), const char* name) {
    (void)suitesFn;
    (void)name;
    return failures;
}

void registerSuite(const char* name, void (*fn)()) {
    suites().push_back(Suite{name, fn});
}

int runAll() {
    Registry& registry = Registry::instance();
    for (const Suite& suite : suites()) {
        registry.currentTest = suite.name;
        std::printf("[ RUN  ] %s\n", suite.name);
        const int before = registry.failures;
        suite.fn();
        if (registry.failures == before) {
            std::printf("[  OK  ] %s\n", suite.name);
        } else {
            std::printf("[ FAIL ] %s\n", suite.name);
        }
    }
    std::printf("\n%d checks, %d failures\n", registry.checks,
                registry.failures);
    return registry.failures == 0 ? 0 : 1;
}

}  // namespace sixlowpan::test
