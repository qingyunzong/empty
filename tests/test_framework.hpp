// Minimal zero-dependency test harness used by the LISP library test suite.
#pragma once

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string>

namespace lisp_test {

inline int& check_count() {
    static int count = 0;
    return count;
}

inline int& failure_count() {
    static int failures = 0;
    return failures;
}

inline void record_failure(const char* file, int line, const std::string& message) {
    ++failure_count();
    std::printf("    FAIL %s:%d: %s\n", file, line, message.c_str());
}

}  // namespace lisp_test

#define LISP_CHECK(condition)                                                                 \
    do {                                                                                      \
        ++lisp_test::check_count();                                                           \
        if (!(condition)) {                                                                  \
            lisp_test::record_failure(__FILE__, __LINE__,                                     \
                                      std::string("check failed: ") + #condition);            \
        }                                                                                     \
    } while (0)

#define LISP_CHECK_EQ(actual, expected)                                                        \
    do {                                                                                      \
        ++lisp_test::check_count();                                                           \
        auto lisp_actual_ = (actual);                                                         \
        auto lisp_expected_ = (expected);                                                      \
        if (!(lisp_actual_ == lisp_expected_)) {                                               \
            lisp_test::record_failure(                                                        \
                __FILE__, __LINE__,                                                           \
                std::string("CHECK_EQ failed: ") + #actual + " != " + #expected);              \
        }                                                                                     \
    } while (0)

#define LISP_CHECK_NEAR(actual, expected, tolerance)                                           \
    do {                                                                                      \
        ++lisp_test::check_count();                                                           \
        double lisp_actual_ = static_cast<double>(actual);                                    \
        double lisp_expected_ = static_cast<double>(expected);                                \
        double lisp_tol_ = static_cast<double>(tolerance);                                    \
        if (std::fabs(lisp_actual_ - lisp_expected_) > lisp_tol_) {                           \
            char lisp_msg_[256];                                                              \
            std::snprintf(lisp_msg_, sizeof(lisp_msg_),                                       \
                          "CHECK_NEAR failed: %s=%.6f expected %.6f +- %.6f", #actual,       \
                          lisp_actual_, lisp_expected_, lisp_tol_);                           \
            lisp_test::record_failure(__FILE__, __LINE__, lisp_msg_);                         \
        }                                                                                     \
    } while (0)

#define RUN_TEST(test_function)                                                                \
    do {                                                                                       \
        std::printf("[ RUN  ] %s\n", #test_function);                                         \
        test_function();                                                                       \
        std::printf("[ DONE ] %s\n", #test_function);                                         \
    } while (0)
