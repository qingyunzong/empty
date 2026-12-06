#pragma once

#include <cstdint>
#include <exception>
#include <functional>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

namespace drbdal_test {

struct TestCase {
    std::string name;
    std::function<void()> fn;
};

inline std::vector<TestCase>& registry() {
    static std::vector<TestCase> cases;
    return cases;
}

struct TestFailure : std::exception {
    explicit TestFailure(std::string message) : message_(std::move(message)) {}
    const char* what() const noexcept override { return message_.c_str(); }
    std::string message_;
};

inline int runAll(int argc, char** argv) {
    std::string filter = argc > 1 ? std::string(argv[1]) : std::string();
    uint32_t executed = 0;
    uint32_t failed = 0;
    for (const TestCase& test : registry()) {
        if (!filter.empty() && test.name.find(filter) == std::string::npos) {
            continue;
        }
        ++executed;
        try {
            test.fn();
            std::cout << "[ PASS ] " << test.name << '\n';
        } catch (const std::exception& ex) {
            ++failed;
            std::cout << "[ FAIL ] " << test.name << ": " << ex.what()
                      << '\n';
        }
    }
    std::cout << executed - failed << '/' << executed << " tests passed\n";
    return failed == 0u ? 0 : 1;
}

}  // namespace drbdal_test

#define TEST_CASE(name)                                                    \
    static void name();                                                    \
    namespace {                                                            \
    struct Registrar_##name {                                              \
        Registrar_##name() {                                               \
            ::drbdal_test::registry().push_back(                          \
                ::drbdal_test::TestCase{#name, &name});                   \
        }                                                                  \
    };                                                                     \
    static Registrar_##name registrar_##name;                             \
    }                                                                      \
    static void name()

#define FAIL_CHECK(expr)                                                   \
    do {                                                                   \
        if (!(expr)) {                                                     \
            std::ostringstream oss;                                        \
            oss << __FILE__ << ':' << __LINE__ << " check failed: " #expr; \
            throw ::drbdal_test::TestFailure(oss.str());                  \
        }                                                                  \
    } while (0)

#define CHECK_TRUE(expr) FAIL_CHECK((expr))
#define CHECK_FALSE(expr) FAIL_CHECK(!(expr))
#define CHECK_EQ(a, b) FAIL_CHECK((a) == (b))
#define CHECK_NE(a, b) FAIL_CHECK((a) != (b))
#define CHECK_LE(a, b) FAIL_CHECK((a) <= (b))
#define CHECK_THROWS(expr, exception_type)                                 \
    do {                                                                   \
        bool caught = false;                                               \
        try {                                                              \
            (void)(expr);                                                  \
        } catch (const exception_type&) {                                  \
            caught = true;                                                 \
        } catch (...) {                                                    \
            FAIL_CHECK(false);                                             \
        }                                                                  \
        FAIL_CHECK(caught);                                                \
    } while (0)
