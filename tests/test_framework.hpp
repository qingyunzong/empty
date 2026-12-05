#pragma once

#include <cstdio>
#include <cstdlib>
#include <functional>
#include <string>
#include <vector>

namespace nsh_test {

struct TestCase {
    std::string name;
    std::function<void()> body;
};

inline std::vector<TestCase>& registry() {
    static std::vector<TestCase> cases;
    return cases;
}

inline int& failure_count() {
    static int failures = 0;
    return failures;
}

inline int& check_count() {
    static int checks = 0;
    return checks;
}

struct Registrar {
    Registrar(const std::string& name, std::function<void()> body) {
        registry().push_back(TestCase{name, std::move(body)});
    }
};

inline void report_failure(const char* expression, const char* file, int line,
                           const std::string& detail) {
    ++failure_count();
    std::fprintf(stderr, "  FAIL %s:%d: %s%s%s\n", file, line, expression,
                 detail.empty() ? "" : " -- ", detail.c_str());
}

template <typename T, typename U>
inline void check_equal(const T& actual, const U& expected, const char* actual_text,
                        const char* expected_text, const char* file, int line) {
    ++check_count();
    if (!(actual == expected)) {
        std::string detail = std::string(actual_text) + " != " + expected_text;
        report_failure(detail.c_str(), file, line,
                       "values differ (see expression)");
    }
}

inline int run_all() {
    int failed_suites = 0;
    for (const TestCase& test : registry()) {
        const int before = failure_count();
        std::printf("[ RUN  ] %s\n", test.name.c_str());
        try {
            test.body();
        } catch (const std::exception& exception) {
            ++failure_count();
            std::fprintf(stderr, "  FAIL unexpected exception: %s\n", exception.what());
        } catch (...) {
            ++failure_count();
            std::fprintf(stderr, "  FAIL unknown exception\n");
        }
        if (failure_count() == before) {
            std::printf("[  OK  ] %s\n", test.name.c_str());
        } else {
            std::printf("[ FAIL ] %s\n", test.name.c_str());
            ++failed_suites;
        }
    }
    std::printf("\n%d suite(s), %d check(s), %d failure(s)\n",
                static_cast<int>(registry().size()), check_count(), failure_count());
    return failed_suites == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}

}  // namespace nsh_test

#define NSH_TEST(suite, name)                                                                      \
    static void suite##_##name##_body();                                                           \
    static nsh_test::Registrar suite##_##name##_registrar(#suite "." #name,                        \
                                                          suite##_##name##_body);                  \
    static void suite##_##name##_body()

#define CHECK(expression)                                                                          \
    do {                                                                                           \
        ++nsh_test::check_count();                                                                 \
        if (!(expression)) {                                                                       \
            nsh_test::report_failure(#expression, __FILE__, __LINE__, "");                         \
        }                                                                                          \
    } while (false)

#define CHECK_EQ(actual, expected)                                                                 \
    do {                                                                                           \
        ++nsh_test::check_count();                                                                 \
        if (!((actual) == (expected))) {                                                           \
            nsh_test::report_failure(#actual " == " #expected, __FILE__, __LINE__, "");            \
        }                                                                                          \
    } while (false)

#define CHECK_NE(actual, expected)                                                                 \
    do {                                                                                           \
        ++nsh_test::check_count();                                                                 \
        if (!((actual) != (expected))) {                                                           \
            nsh_test::report_failure(#actual " != " #expected, __FILE__, __LINE__, "");            \
        }                                                                                          \
    } while (false)
