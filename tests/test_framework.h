// Minimal dependency-free test harness.
#pragma once

#include <cstdio>
#include <cstdlib>
#include <functional>
#include <stdexcept>
#include <string>
#include <vector>

namespace sv2test {

struct TestCase {
    std::string name;
    std::function<void()> fn;
};

inline std::vector<TestCase>& registry() {
    static std::vector<TestCase> tests;
    return tests;
}

struct Registrar {
    Registrar(const std::string& name, std::function<void()> fn) {
        registry().push_back(TestCase{name, std::move(fn)});
    }
};

inline int run_all() {
    int failed = 0;
    for (const TestCase& tc : registry()) {
        try {
            tc.fn();
            std::printf("[ PASS ] %s\n", tc.name.c_str());
        } catch (const std::exception& e) {
            ++failed;
            std::printf("[ FAIL ] %s: %s\n", tc.name.c_str(), e.what());
        } catch (...) {
            ++failed;
            std::printf("[ FAIL ] %s: unknown exception\n", tc.name.c_str());
        }
    }
    std::printf("\n%zu tests, %d failed\n", registry().size(), failed);
    return failed == 0 ? 0 : 1;
}

}  // namespace sv2test

#define TEST_CASE(name)                                                    \
    static void name##_body();                                             \
    static ::sv2test::Registrar name##_registrar(#name, name##_body);      \
    static void name##_body()

#define CHECK(cond)                                                        \
    do {                                                                   \
        if (!(cond)) {                                                     \
            throw std::runtime_error(std::string("CHECK failed: ") +      \
                                     #cond + " at " + __FILE__ + ":" +    \
                                     std::to_string(__LINE__));           \
        }                                                                  \
    } while (0)

#define CHECK_EQ(a, b)                                                     \
    do {                                                                   \
        auto _va = (a);                                                    \
        auto _vb = (b);                                                    \
        if (!(_va == _vb)) {                                               \
            throw std::runtime_error(std::string("CHECK_EQ failed: ") +   \
                                     #a " == " #b " at " + __FILE__ +     \
                                     ":" + std::to_string(__LINE__));     \
        }                                                                  \
    } while (0)
