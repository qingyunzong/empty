#pragma once

#include <functional>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

namespace alerteng::test {

struct TestCase {
    std::string suite;
    std::string name;
    std::function<void()> fn;
};

std::vector<TestCase>& registry();

struct Registrar {
    Registrar(std::string suite, std::string name, std::function<void()> fn);
};

struct AssertionError {
    std::string message;
};

void fail(const std::string& message);

template <typename T, typename U>
void checkEqual(const T& actual, const U& expected, const char* expr, int line) {
    if (!(actual == expected)) {
        std::ostringstream out;
        out << "line " << line << ": " << expr << " mismatch";
        fail(out.str());
    }
}

template <typename T>
void checkTrue(const T& condition, const char* expr, int line) {
    if (!condition) {
        std::ostringstream out;
        out << "line " << line << ": expected true: " << expr;
        fail(out.str());
    }
}

}  // namespace alerteng::test

#define TEST(suite, name)                                                          \
    static void suite##_##name##_body();                                           \
    static ::alerteng::test::Registrar suite##_##name##_registrar(                 \
        #suite, #name, suite##_##name##_body);                                     \
    static void suite##_##name##_body()

#define CHECK_EQ(actual, expected)                                                 \
    ::alerteng::test::checkEqual((actual), (expected), #actual " == " #expected,   \
                                 __LINE__)

#define CHECK_TRUE(condition)                                                      \
    ::alerteng::test::checkTrue((condition), #condition, __LINE__)

#define CHECK_FALSE(condition) CHECK_TRUE(!(condition))
