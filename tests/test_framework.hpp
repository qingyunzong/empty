#ifndef PROFMERGE_TEST_FRAMEWORK_HPP
#define PROFMERGE_TEST_FRAMEWORK_HPP

#include <cmath>
#include <functional>
#include <iostream>
#include <string>
#include <vector>

namespace profmerge_test {

struct TestCase {
    std::string name;
    std::function<void()> body;
};

inline std::vector<TestCase>& registry() {
    static std::vector<TestCase> cases;
    return cases;
}

struct Registrar {
    Registrar(const std::string& name, std::function<void()> body) {
        registry().push_back({name, std::move(body)});
    }
};

struct AssertionError {
    std::string message;
};

inline int runAll() {
    int failed = 0;
    for (const TestCase& test_case : registry()) {
        try {
            test_case.body();
            std::cout << "[ PASS ] " << test_case.name << '\n';
        } catch (const AssertionError& error) {
            ++failed;
            std::cout << "[ FAIL ] " << test_case.name << ": "
                      << error.message << '\n';
        } catch (const std::exception& error) {
            ++failed;
            std::cout << "[ FAIL ] " << test_case.name
                      << " (exception): " << error.what() << '\n';
        }
    }
    std::cout << (registry().size() - static_cast<std::size_t>(failed))
              << '/' << registry().size() << " tests passed\n";
    return failed == 0 ? 0 : 1;
}

template <typename T>
inline std::string describe(const T& value) {
    return std::to_string(value);
}

inline std::string describe(const std::string& value) {
    return value;
}

inline std::string describe(long double value) {
    return std::to_string(value);
}

}  // namespace profmerge_test

#define TEST_CASE(name)                                                    \
    static void name();                                                    \
    static ::profmerge_test::Registrar registrar_##name(#name, name);      \
    static void name()

#define CHECK(condition)                                                   \
    do {                                                                   \
        if (!(condition)) {                                                \
            throw ::profmerge_test::AssertionError{                       \
                    std::string("CHECK failed: ") + #condition +          \
                    " at " + __FILE__ + ":" +                             \
                    std::to_string(__LINE__)};                             \
        }                                                                  \
    } while (0)

#define CHECK_EQ(actual, expected)                                         \
    do {                                                                   \
        auto actual_value = (actual);                                      \
        auto expected_value = (expected);                                  \
        if (!(actual_value == expected_value)) {                           \
            throw ::profmerge_test::AssertionError{                       \
                    std::string("CHECK_EQ failed: ") + #actual +          \
                    " == " + #expected + " (got " +                       \
                    ::profmerge_test::describe(actual_value) +            \
                    ", want " +                                           \
                    ::profmerge_test::describe(expected_value) + ")"};    \
        }                                                                  \
    } while (0)

#define CHECK_NEAR(actual, expected, tolerance)                            \
    do {                                                                   \
        long double actual_value = static_cast<long double>(actual);       \
        long double expected_value =                                       \
                static_cast<long double>(expected);                        \
        long double tolerance_value =                                      \
                static_cast<long double>(tolerance);                       \
        if (std::fabsl(actual_value - expected_value) >                    \
            tolerance_value) {                                             \
            throw ::profmerge_test::AssertionError{                       \
                    std::string("CHECK_NEAR failed: ") + #actual +        \
                    " ~= " + #expected + " (got " +                       \
                    std::to_string(actual_value) + ", want " +             \
                    std::to_string(expected_value) + ")"};                 \
        }                                                                  \
    } while (0)

#endif
