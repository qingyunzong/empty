// SPDX-License-Identifier: MIT
//
// Minimal zero-dependency test runner used by the skmap acceptance suite.
#pragma once

#include <cstdio>
#include <exception>
#include <functional>
#include <sstream>
#include <string>
#include <type_traits>
#include <vector>

namespace skmap_test {

struct TestCase {
    std::string name;
    std::function<void()> function;
};

inline std::vector<TestCase>& test_registry() {
    static std::vector<TestCase> registry;
    return registry;
}

struct Registrar {
    Registrar(const char* name, std::function<void()> function) {
        test_registry().push_back(TestCase{name, std::move(function)});
    }
};

class AssertionError : public std::runtime_error {
public:
    AssertionError(const char* file, int line, const std::string& message)
        : std::runtime_error(format(file, line, message)) {}

private:
    static std::string format(const char* file, int line, const std::string& message) {
        std::ostringstream out;
        out << file << ':' << line << ": assertion failed: " << message;
        return out.str();
    }
};

template <typename T>
std::string format_one(const T& value) {
    std::ostringstream out;
    if constexpr (std::is_enum<T>::value) {
        out << static_cast<long long>(static_cast<std::underlying_type_t<T>>(value));
    } else {
        out << value;
    }
    return out.str();
}

template <typename A, typename B>
std::string format_values(const A& actual, const B& expected) {
    return "expected " + format_one(expected) + ", got " + format_one(actual);
}

} // namespace skmap_test

#define SK_TEST(name)                                                                              \
    static void sk_test_body_##name();                                                             \
    static ::skmap_test::Registrar sk_test_registrar_##name(#name, sk_test_body_##name);           \
    static void sk_test_body_##name()

#define SK_CHECK(condition)                                                                        \
    do {                                                                                           \
        if (!(condition)) {                                                                        \
            throw ::skmap_test::AssertionError(__FILE__, __LINE__, #condition);                    \
        }                                                                                          \
    } while (false)

#define SK_CHECK_EQ(actual, expected)                                                              \
    do {                                                                                           \
        auto sk_actual_value_ = (actual);                                                          \
        auto sk_expected_value_ = (expected);                                                      \
        if (!(sk_actual_value_ == sk_expected_value_)) {                                           \
            throw ::skmap_test::AssertionError(                                                    \
                __FILE__, __LINE__,                                                                \
                #actual " == " #expected " (" +                                                    \
                    ::skmap_test::format_values(sk_actual_value_, sk_expected_value_) + ")");      \
        }                                                                                          \
    } while (false)

#define SK_CHECK_NE(actual, expected)                                                              \
    do {                                                                                           \
        auto sk_actual_value_ = (actual);                                                          \
        auto sk_expected_value_ = (expected);                                                      \
        if (sk_actual_value_ == sk_expected_value_) {                                              \
            throw ::skmap_test::AssertionError(                                                    \
                __FILE__, __LINE__,                                                                \
                #actual " != " #expected " (both equal)");                                         \
        }                                                                                          \
    } while (false)

#define SK_CHECK_THROWS(expression, exception_type)                                                \
    do {                                                                                           \
        bool sk_threw_ = false;                                                                    \
        try {                                                                                      \
            (void)(expression);                                                                    \
        } catch (const exception_type&) {                                                          \
            sk_threw_ = true;                                                                      \
        } catch (...) {                                                                            \
            throw ::skmap_test::AssertionError(__FILE__, __LINE__,                                  \
                                              #expression " threw wrong exception");               \
        }                                                                                          \
        if (!sk_threw_) {                                                                          \
            throw ::skmap_test::AssertionError(__FILE__, __LINE__,                                 \
                                              #expression " did not throw " #exception_type);      \
        }                                                                                          \
    } while (false)
