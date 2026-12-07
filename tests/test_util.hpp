#pragma once

#include <cmath>
#include <cstdio>
#include <string>

namespace adtest {

inline int& checkCount() { static int n = 0; return n; }
inline int& failureCount() { static int n = 0; return n; }

inline void reportFailure(const char* expr, const char* file, int line,
                         const std::string& detail = "") {
    ++failureCount();
    std::printf("  [FAIL] %s:%d  %s %s\n", file, line, expr, detail.c_str());
}

inline bool nearlyEqual(double a, double b, double tol) {
    if (std::isnan(a) || std::isnan(b)) return false;
    double scale = std::max(1.0, std::max(std::abs(a), std::abs(b)));
    return std::abs(a - b) <= tol * scale;
}

struct TestSummary {
    const char* name;
    explicit TestSummary(const char* n) : name(n) {}
    ~TestSummary() {
        std::printf("==== %s: %d checks, %d failures ====\n",
                    name, checkCount(), failureCount());
    }
};

}  // namespace adtest

#define AD_CHECK(cond)                                                                      \
    do {                                                                                   \
        ++::adtest::checkCount();                                                          \
        if (!(cond)) ::adtest::reportFailure(#cond, __FILE__, __LINE__);                   \
    } while (0)

#define AD_CHECK_NEAR(a, b, tol)                                                           \
    do {                                                                                   \
        double _ad_a = static_cast<double>(a);                                             \
        double _ad_b = static_cast<double>(b);                                             \
        ++::adtest::checkCount();                                                          \
        if (!::adtest::nearlyEqual(_ad_a, _ad_b, (tol))) {                                 \
            char _ad_buf[256];                                                             \
            std::snprintf(_ad_buf, sizeof(_ad_buf), "| got=%.12g expected=%.12g tol=%.3g", \
                          _ad_a, _ad_b, static_cast<double>(tol));                          \
            ::adtest::reportFailure(#a " ~= " #b, __FILE__, __LINE__, _ad_buf);            \
        }                                                                                  \
    } while (0)

#define AD_CHECK_GE(a, b)                                                                  \
    do {                                                                                   \
        double _ad_a = static_cast<double>(a);                                             \
        double _ad_b = static_cast<double>(b);                                             \
        ++::adtest::checkCount();                                                          \
        if (!(_ad_a >= _ad_b)) {                                                           \
            char _ad_buf[256];                                                             \
            std::snprintf(_ad_buf, sizeof(_ad_buf), "| got=%.12g need >= %.12g", _ad_a,    \
                          _ad_b);                                                          \
            ::adtest::reportFailure(#a " >= " #b, __FILE__, __LINE__, _ad_buf);            \
        }                                                                                  \
    } while (0)

#define AD_CHECK_LE(a, b)                                                                  \
    do {                                                                                   \
        double _ad_a = static_cast<double>(a);                                             \
        double _ad_b = static_cast<double>(b);                                             \
        ++::adtest::checkCount();                                                          \
        if (!(_ad_a <= _ad_b)) {                                                           \
            char _ad_buf[256];                                                             \
            std::snprintf(_ad_buf, sizeof(_ad_buf), "| got=%.12g need <= %.12g", _ad_a,    \
                          _ad_b);                                                          \
            ::adtest::reportFailure(#a " <= " #b, __FILE__, __LINE__, _ad_buf);            \
        }                                                                                  \
    } while (0)

#define AD_TEST_MAIN(name)                                                                 \
    int main() {                                                                           \
        ::adtest::TestSummary _ad_summary(name);                                           \
        runTests();                                                                        \
        return ::adtest::failureCount() == 0 ? 0 : 1;                                     \
    }
