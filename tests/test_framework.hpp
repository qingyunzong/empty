#pragma once

#include <cstdio>
#include <sstream>
#include <string>
#include <type_traits>
#include <vector>

namespace dmi_test {

extern int g_checks;
extern int g_failures;

void report_failure(const char* file, int line, const std::string& message);

template <typename T>
struct is_std_vector : std::false_type {};

template <typename V, typename Alloc>
struct is_std_vector<std::vector<V, Alloc>> : std::true_type {
    using value_type = V;
};

template <typename T>
std::string describe_value(const T& value) {
    if constexpr (std::is_enum_v<T>) {
        return std::to_string(static_cast<long long>(value));
    } else if constexpr (is_std_vector<T>::value) {
        std::ostringstream oss;
        oss << '[';
        bool first = true;
        for (const auto& element : value) {
            if (!first) {
                oss << ", ";
            }
            first = false;
            oss << describe_value(element);
        }
        oss << ']';
        return oss.str();
    } else {
        std::ostringstream oss;
        oss << value;
        return oss.str();
    }
}

inline void check_true(const char* file, int line, bool condition, const char* expression) {
    ++g_checks;
    if (!condition) {
        report_failure(file, line, std::string("CHECK failed: ") + expression);
    }
}

template <typename A, typename B>
inline void check_eq(const char* file, int line, const char* expr_a, const char* expr_b,
                      const A& actual, const B& expected) {
    ++g_checks;
    if (!(actual == expected)) {
        std::string message = std::string("CHECK_EQ failed: ") + expr_a + " == " + expr_b +
                              " | actual=" + describe_value(actual) +
                              " expected=" + describe_value(expected);
        report_failure(file, line, message);
    }
}

template <typename A, typename B>
inline void check_ne(const char* file, int line, const char* expr_a, const char* expr_b,
                     const A& actual, const B& expected) {
    ++g_checks;
    if (actual == expected) {
        std::string message = std::string("CHECK_NE failed: ") + expr_a + " != " + expr_b +
                              " | both=" + describe_value(actual);
        report_failure(file, line, message);
    }
}

inline void section(const char* name) {
    std::printf("  [case] %s\n", name);
    std::fflush(stdout);
}

}  // namespace dmi_test

#define DMI_CHECK(cond) \
    ::dmi_test::check_true(__FILE__, __LINE__, static_cast<bool>(cond), #cond)

#define DMI_CHECK_EQ(actual, expected) \
    ::dmi_test::check_eq(__FILE__, __LINE__, #actual, #expected, (actual), (expected))

#define DMI_CHECK_NE(actual, expected) \
    ::dmi_test::check_ne(__FILE__, __LINE__, #actual, #expected, (actual), (expected))

#define DMI_REQUIRE(cond)                                                                          \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            ::dmi_test::report_failure(__FILE__, __LINE__, std::string("REQUIRE failed: ") + #cond); \
            return;                                                                                \
        }                                                                                          \
    } while (0)
