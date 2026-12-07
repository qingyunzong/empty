#pragma once

#include <cstddef>
#include <string>
#include <vector>

namespace test {

using TestFunction = void (*)();

struct TestCase {
    const char* name;
    TestFunction function;
};

std::vector<TestCase>& registry();
void recordFailure(const char* file, int line, const std::string& message);
std::size_t failureCount();
bool registerTest(const char* name, TestFunction function);

}  // namespace test

#define TEST_CASE(name)                                                    \
    static void name();                                                    \
    namespace {                                                            \
    const bool name##_registered = ::test::registerTest(#name, &name);     \
    }                                                                      \
    static void name()

#define CHECK(condition)                                                   \
    do {                                                                   \
        if (!(condition)) {                                                \
            ::test::recordFailure(__FILE__, __LINE__, #condition);         \
        }                                                                  \
    } while (false)

#define CHECK_EQ(actual, expected)                                         \
    do {                                                                   \
        if (!((actual) == (expected))) {                                   \
            ::test::recordFailure(__FILE__, __LINE__,                      \
                                  std::string(#actual) + " == " + #expected); \
        }                                                                  \
    } while (false)
