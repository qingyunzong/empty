#ifndef AMQPLITE_TEST_FRAMEWORK_HPP
#define AMQPLITE_TEST_FRAMEWORK_HPP

#include <cstdio>
#include <cstdlib>
#include <functional>
#include <stdexcept>
#include <string>
#include <vector>

namespace amqplite_test {

struct TestCase {
    std::string name;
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

struct AssertionError : std::runtime_error {
    explicit AssertionError(const std::string& msg)
        : std::runtime_error(msg) {}
};

}  // namespace amqplite_test

#define TEST_CASE(name)                                                    \
    static void name##_body();                                             \
    static ::amqplite_test::Registrar name##_registrar(#name,             \
                                                       name##_body);       \
    static void name##_body()

#define CHECK(cond)                                                        \
    do {                                                                   \
        if (!(cond)) {                                                     \
            throw ::amqplite_test::AssertionError(                        \
                std::string("CHECK failed: ") + #cond + " at " +          \
                __FILE__ + ":" + std::to_string(__LINE__));               \
        }                                                                  \
    } while (0)

#define CHECK_EQ(a, b)                                                     \
    do {                                                                   \
        auto va_ = (a);                                                    \
        auto vb_ = (b);                                                    \
        if (!(va_ == vb_)) {                                               \
            throw ::amqplite_test::AssertionError(                        \
                std::string("CHECK_EQ failed: ") + #a + " != " + #b +     \
                " at " + __FILE__ + ":" + std::to_string(__LINE__));      \
        }                                                                  \
    } while (0)

#define CHECK_ERR(err, expected)                                           \
    do {                                                                   \
        const auto& e_ = (err);                                            \
        if (e_.code != (expected)) {                                       \
            throw ::amqplite_test::AssertionError(                        \
                std::string("CHECK_ERR failed: expected ") + #expected +  \
                " got " + std::to_string(static_cast<int>(e_.code)) +      \
                " at " + __FILE__ + ":" + std::to_string(__LINE__));      \
        }                                                                  \
    } while (0)

#define RUN_ALL_TESTS() ::amqplite_test::run_all()

#endif  // AMQPLITE_TEST_FRAMEWORK_HPP
