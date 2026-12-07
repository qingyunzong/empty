#pragma once

#include <cstdio>
#include <cstdlib>
#include <functional>
#include <string>
#include <vector>

namespace glr_test {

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
        registry().push_back(TestCase{name, std::move(body)});
    }
};

inline int run_all() {
    int failed = 0;
    for (const TestCase& test : registry()) {
        try {
            test.body();
            std::printf("[ PASS ] %s\n", test.name.c_str());
        } catch (const std::exception& error) {
            ++failed;
            std::printf("[ FAIL ] %s: %s\n", test.name.c_str(), error.what());
        } catch (...) {
            ++failed;
            std::printf("[ FAIL ] %s: unknown exception\n", test.name.c_str());
        }
    }
    std::printf("\n%d tests, %d failed\n",
                static_cast<int>(registry().size()), failed);
    return failed == 0 ? 0 : 1;
}

}  // namespace glr_test

#define GLR_CONCAT_IMPL(left, right) left##right
#define GLR_CONCAT(left, right) GLR_CONCAT_IMPL(left, right)

#define TEST_CASE(name)                                                      \
    static void GLR_CONCAT(glr_test_body_, __LINE__)();                      \
    static ::glr_test::Registrar GLR_CONCAT(glr_test_reg_, __LINE__)(        \
        name, &GLR_CONCAT(glr_test_body_, __LINE__));                        \
    static void GLR_CONCAT(glr_test_body_, __LINE__)()

#define CHECK(condition)                                                     \
    do {                                                                     \
        if (!(condition)) {                                                  \
            throw std::runtime_error(std::string("CHECK failed: ") +         \
                                     #condition);                            \
        }                                                                    \
    } while (false)

#define CHECK_EQ(actual, expected)                                           \
    do {                                                                     \
        auto glr_actual = (actual);                                          \
        auto glr_expected = (expected);                                      \
        if (!(glr_actual == glr_expected)) {                                 \
            throw std::runtime_error(std::string("CHECK_EQ failed: ") +      \
                                     #actual + " == " + #expected);          \
        }                                                                    \
    } while (false)
