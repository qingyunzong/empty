#pragma once

#include <cstdio>
#include <exception>
#include <functional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

namespace gsb::test {

struct TestCase {
    std::string name;
    std::function<void()> fn;
};

inline std::vector<TestCase>& registry() {
    static std::vector<TestCase> cases;
    return cases;
}

inline int registerTest(const char* name, std::function<void()> fn) {
    registry().push_back(TestCase{name, std::move(fn)});
    return 0;
}

struct Counters {
    int checks = 0;
    int failures = 0;
};

inline Counters& counters() {
    static Counters c;
    return c;
}

class CheckFailure : public std::runtime_error {
public:
    explicit CheckFailure(const std::string& message) : std::runtime_error(message) {}
};

[[noreturn]] inline void failCheck(const std::string& message) {
    ++counters().failures;
    throw CheckFailure(message);
}

inline void checkTrue(bool condition, const char* expression, const char* file, int line) {
    ++counters().checks;
    if (!condition) {
        std::ostringstream out;
        out << file << ':' << line << " CHECK failed: " << expression;
        failCheck(out.str());
    }
}

template <typename T>
std::string stringifyScalar(const T& value) {
    std::ostringstream out;
    out << value;
    return out.str();
}

template <typename T>
std::string stringifyVector(const std::vector<T>& values) {
    std::ostringstream out;
    out << "[";
    for (std::size_t i = 0; i < values.size(); ++i) {
        if (i != 0) {
            out << ", ";
        }
        out << stringifyScalar(values[i]);
    }
    out << "]";
    return out.str();
}

template <typename A, typename B>
void checkEqual(const A& actual, const B& expected, const char* actual_expr,
                const char* expected_expr, const char* file, int line) {
    ++counters().checks;
    if (!(actual == expected)) {
        std::ostringstream out;
        out << file << ':' << line << " CHECK_EQ failed: " << actual_expr << " == "
            << expected_expr;
        failCheck(out.str());
    }
}

template <typename A, typename B>
void checkNotEqual(const A& actual, const B& expected, const char* actual_expr,
                   const char* expected_expr, const char* file, int line) {
    ++counters().checks;
    if (actual == expected) {
        std::ostringstream out;
        out << file << ':' << line << " CHECK_NE failed: " << actual_expr
            << " != " << expected_expr;
        failCheck(out.str());
    }
}

} // namespace gsb::test

#define GSB_TEST_CONCAT_INNER(a, b) a##b
#define GSB_TEST_CONCAT(a, b) GSB_TEST_CONCAT_INNER(a, b)

#define TEST_CASE(name)                                                                          \
    static void GSB_TEST_CONCAT(gsb_test_fn_, name)();                                           \
    static int GSB_TEST_CONCAT(gsb_test_reg_, name) =                                            \
        ::gsb::test::registerTest(#name, &GSB_TEST_CONCAT(gsb_test_fn_, name));                  \
    static void GSB_TEST_CONCAT(gsb_test_fn_, name)()

#define CHECK(condition) ::gsb::test::checkTrue((condition), #condition, __FILE__, __LINE__)

#define CHECK_EQ(actual, expected)                                                               \
    ::gsb::test::checkEqual((actual), (expected), #actual, #expected, __FILE__, __LINE__)

#define CHECK_NE(actual, expected)                                                               \
    ::gsb::test::checkNotEqual((actual), (expected), #actual, #expected, __FILE__, __LINE__)

#define CHECK_THROWS(expression)                                                                 \
    do {                                                                                         \
        bool gsb_threw = false;                                                                  \
        try {                                                                                    \
            (void)(expression);                                                                  \
        } catch (...) {                                                                          \
            gsb_threw = true;                                                                    \
        }                                                                                        \
        if (!gsb_threw) {                                                                        \
            ::gsb::test::failCheck(std::string(__FILE__) + ":" + std::to_string(__LINE__) +      \
                                   " CHECK_THROWS failed: " #expression);                        \
        }                                                                                        \
    } while (0)
