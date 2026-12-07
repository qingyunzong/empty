#pragma once

#include <exception>
#include <functional>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

namespace minitest {

struct TestCase {
    std::string name;
    std::function<void()> run;
};

std::vector<TestCase>& registry();
int register_case(const char* name, std::function<void()> fn);

class CheckFailure : public std::runtime_error {
public:
    explicit CheckFailure(const std::string& message)
        : std::runtime_error(message) {}
};

inline void check(bool condition, const std::string& expression,
                  const char* file, int line, const std::string& detail) {
    if (condition) {
        return;
    }
    std::ostringstream out;
    out << file << ':' << line << " CHECK failed: " << expression;
    if (!detail.empty()) {
        out << " (" << detail << ')';
    }
    throw CheckFailure(out.str());
}

template <typename A, typename B>
inline void check_equal(const A& actual, const B& expected,
                        const std::string& actual_expr,
                        const std::string& expected_expr,
                        const char* file, int line) {
    if (actual == expected) {
        return;
    }
    std::ostringstream out;
    out << file << ':' << line << " CHECK_EQ failed: " << actual_expr
        << " == " << expected_expr << " [actual=" << actual
        << ", expected=" << expected << ']';
    throw CheckFailure(out.str());
}

}  // namespace minitest

#define MT_PASTE2(a, b) a##b
#define MT_PASTE(a, b) MT_PASTE2(a, b)

#define TEST_CASE(name)                                                       \
    static void MT_PASTE(mt_test_body_, __LINE__)();                          \
    static const int MT_PASTE(mt_reg_, __LINE__) =                            \
        ::minitest::register_case(#name,                                     \
                                  &MT_PASTE(mt_test_body_, __LINE__));      \
    static void MT_PASTE(mt_test_body_, __LINE__)()

#define CHECK(cond)                                                          \
    ::minitest::check(static_cast<bool>(cond), #cond, __FILE__, __LINE__, "")

#define CHECK_MSG(cond, message)                                             \
    ::minitest::check(static_cast<bool>(cond), #cond, __FILE__, __LINE__,   \
                      (message))

#define CHECK_EQ(actual, expected)                                           \
    ::minitest::check_equal((actual), (expected), #actual, #expected,        \
                            __FILE__, __LINE__)

#define CHECK_THROWS(expr)                                                   \
    do {                                                                     \
        bool mt_threw_ = false;                                              \
        try {                                                                \
            (void)(expr);                                                    \
        } catch (const std::exception&) {                                    \
            mt_threw_ = true;                                                \
        }                                                                    \
        CHECK_MSG(mt_threw_, "expected exception from " #expr);              \
    } while (0)

#define CHECK_THROWS_MSG(expr, message)                                      \
    do {                                                                     \
        bool mt_threw_ = false;                                              \
        try {                                                                \
            (void)(expr);                                                    \
        } catch (const std::exception&) {                                    \
            mt_threw_ = true;                                                \
        }                                                                    \
        CHECK_MSG(mt_threw_, (message));                                     \
    } while (0)
