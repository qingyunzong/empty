#pragma once

#include <cstdio>
#include <cstdlib>
#include <sstream>
#include <string>
#include <type_traits>
#include <utility>

namespace sb_test {

template <typename Value>
std::string stringify(const Value& value) {
    std::ostringstream stream;
    if constexpr (std::is_enum_v<Value>) {
        stream << static_cast<std::underlying_type_t<Value>>(value);
    } else {
        stream << value;
    }
    return stream.str();
}

template <typename Actual, typename Expected>
void check_eq(const Actual& actual, const Expected& expected,
              const char* actual_expression, const char* expected_expression,
              const char* file, int line) {
    if (actual == expected) {
        return;
    }

    const std::string actual_text = stringify(actual);
    const std::string expected_text = stringify(expected);

    std::fprintf(stderr,
                 "SB equality check failed: %s == %s\n"
                 "  actual:   %s\n"
                 "  expected: %s\n"
                 "  location: %s:%d\n",
                 actual_expression, expected_expression,
                 actual_text.c_str(), expected_text.c_str(),
                 file, line);
    std::abort();
}

[[noreturn]] inline void check_failed(const char* expression,
                                      const char* file, int line) {
    std::fprintf(stderr, "SB check failed: %s\nlocation: %s:%d\n",
                 expression, file, line);
    std::abort();
}

} // namespace sb_test

#define SB_CHECK(condition)                                                       \
    do {                                                                          \
        if (!(condition)) {                                                       \
            ::sb_test::check_failed(#condition, __FILE__, __LINE__);             \
        }                                                                         \
    } while (0)

#define SB_CHECK_EQ(actual, expected)                                            \
    ::sb_test::check_eq((actual), (expected), #actual, #expected,                \
                        __FILE__, __LINE__)
