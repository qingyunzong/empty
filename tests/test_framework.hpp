#pragma once

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <string>
#include <vector>

namespace lora_sgmv_test {

struct TestCase {
    const char* name;
    std::function<void()> fn;
};

inline std::vector<TestCase>& registry() {
    static std::vector<TestCase> cases;
    return cases;
}

struct Registrar {
    Registrar(const char* name, std::function<void()> fn) {
        registry().push_back(TestCase{name, std::move(fn)});
    }
};

struct AssertionError {
    std::string message;
};

inline void reportFailure(const char* expr, const char* file, int line,
                          const std::string& detail) {
    std::string msg = std::string(file) + ":" + std::to_string(line) +
                      ": CHECK failed: " + expr;
    if (!detail.empty()) {
        msg += " (" + detail + ")";
    }
    throw AssertionError{msg};
}

inline int runAll() {
    int passed = 0;
    int failed = 0;
    for (const TestCase& tc : registry()) {
        try {
            tc.fn();
            std::printf("[ PASS ] %s\n", tc.name);
            ++passed;
        } catch (const AssertionError& e) {
            std::printf("[ FAIL ] %s\n          %s\n", tc.name,
                        e.message.c_str());
            ++failed;
        } catch (const std::exception& e) {
            std::printf("[ FAIL ] %s\n          unexpected exception: %s\n",
                        tc.name, e.what());
            ++failed;
        }
    }
    std::printf("\n%d passed, %d failed, %zu total\n", passed, failed,
                registry().size());
    return failed == 0 ? 0 : 1;
}

}  // namespace lora_sgmv_test

#define TEST_CASE(name)                                                    \
    static void name##_impl();                                             \
    static ::lora_sgmv_test::Registrar name##_registrar(                   \
        #name, &name##_impl);                                              \
    static void name##_impl()

#define CHECK(cond)                                                    \
    do {                                                               \
        if (!(cond)) {                                                 \
            ::lora_sgmv_test::reportFailure(#cond, __FILE__, __LINE__, \
                                            std::string{});            \
        }                                                              \
    } while (0)

#define CHECK_MSG(cond, detail)                                        \
    do {                                                               \
        if (!(cond)) {                                                 \
            ::lora_sgmv_test::reportFailure(#cond, __FILE__, __LINE__, \
                                            (detail));                 \
        }                                                              \
    } while (0)

#define CHECK_EQ(a, b)                                                         \
    do {                                                                       \
        auto _va = (a);                                                        \
        auto _vb = (b);                                                        \
        if (!(_va == _vb)) {                                                   \
            ::lora_sgmv_test::reportFailure(#a " == " #b, __FILE__, __LINE__, \
                                            std::string{});                    \
        }                                                                      \
    } while (0)

#define CHECK_NEAR(a, b, tol)                                                  \
    do {                                                                       \
        const double _diff = std::fabs(static_cast<double>(a) -                \
                                       static_cast<double>(b));                \
        if (!(_diff <= (tol))) {                                               \
            ::lora_sgmv_test::reportFailure(#a " ~= " #b, __FILE__, __LINE__, \
                                            "diff=" + std::to_string(_diff));  \
        }                                                                      \
    } while (0)
