#pragma once

#include <cstdio>
#include <exception>
#include <functional>
#include <sstream>
#include <typeinfo>
#include <string>
#include <vector>

#include "machochain/error.hpp"

namespace mctest {

struct TestFailure : std::exception {
    std::string message;
    explicit TestFailure(std::string msg) : message(std::move(msg)) {}
    const char* what() const noexcept override { return message.c_str(); }
};

struct TestCase {
    std::string name;
    std::function<void()> function;
};

inline std::vector<TestCase>& registry() {
    static std::vector<TestCase> cases;
    return cases;
}

inline int runAll(const char* filter) {
    int failures = 0;
    int run = 0;
    for (const TestCase& test : registry()) {
        if (filter != nullptr && *filter != '\0' &&
            test.name.find(filter) == std::string::npos) {
            continue;
        }
        ++run;
        std::printf("[ RUN  ] %s\n", test.name.c_str());
        try {
            test.function();
            std::printf("[  OK  ] %s\n", test.name.c_str());
        } catch (const std::exception& ex) {
            ++failures;
            std::printf("[ FAIL ] %s: %s\n", test.name.c_str(), ex.what());
        } catch (...) {
            ++failures;
            std::printf("[ FAIL ] %s: unknown exception\n", test.name.c_str());
        }
    }
    std::printf("\n%d test(s) run, %d failure(s)\n", run, failures);
    return failures == 0 ? 0 : 1;
}

inline std::string locationMessage(const char* file, int line,
                                   const std::string& detail) {
    std::ostringstream out;
    out << file << ':' << line << " CHECK failed: " << detail;
    return out.str();
}

} // namespace mctest

#define MC_STRINGIFY_IMPL(value) #value
#define MC_STRINGIFY(value) MC_STRINGIFY_IMPL(value)

#define MC_CONCAT_IMPL(a, b) a##b
#define MC_CONCAT(a, b) MC_CONCAT_IMPL(a, b)

#define MC_TEST(name)                                                          \
    static void MC_CONCAT(mc_test_function_, __LINE__)();                     \
    namespace {                                                                \
    struct MC_CONCAT(McTestRegistration_, __LINE__) {                          \
        MC_CONCAT(McTestRegistration_, __LINE__)() {                           \
            ::mctest::registry().push_back(                                    \
                {name, &MC_CONCAT(mc_test_function_, __LINE__)});              \
        }                                                                      \
    } MC_CONCAT(mc_test_registration_, __LINE__);                              \
    }                                                                          \
    static void MC_CONCAT(mc_test_function_, __LINE__)()

#define CHECK(condition)                                                       \
    do {                                                                       \
        if (!(condition)) {                                                    \
            throw ::mctest::TestFailure(::mctest::locationMessage(            \
                __FILE__, __LINE__, "condition " #condition));                 \
        }                                                                      \
    } while (0)

#define CHECK_EQ(actual, expected)                                            \
    do {                                                                       \
        auto mc_actual_ = (actual);                                            \
        auto mc_expected_ = (expected);                                        \
        if (!(mc_actual_ == mc_expected_)) {                                    \
            std::ostringstream mc_out_;                                        \
            mc_out_ << __FILE__ << ':' << __LINE__                                            \
                    << " CHECK_EQ failed: " #actual " == " #expected            \
                    << " (actual=" << mc_actual_ << ", expected=" << mc_expected_ << ')';  \
            throw ::mctest::TestFailure(mc_out_.str());                        \
        }                                                                      \
    } while (0)

#define CHECK_NE(actual, expected)                                            \
    do {                                                                       \
        auto mc_actual_ = (actual);                                            \
        auto mc_expected_ = (expected);                                        \
        if (mc_actual_ == mc_expected_) {                                      \
            std::ostringstream mc_out_;                                        \
            mc_out_ << __FILE__ << ':' << __LINE__                                            \
                    << " CHECK_NE failed: " #actual " != " #expected;         \
            throw ::mctest::TestFailure(mc_out_.str());                        \
        }                                                                      \
    } while (0)

#define CHECK_THROWS_ERROR(expression)                                         \
    do {                                                                       \
        bool mc_threw_ = false;                                                \
        try {                                                                  \
            (void)(expression);                                                \
        } catch (const ::machochain::Error&) {                                 \
            mc_threw_ = true;                                                  \
        } catch (const std::exception& mc_ex_) {                                \
            throw ::mctest::TestFailure(::mctest::locationMessage(             \
                __FILE__, __LINE__,                                            \
                std::string("expected machochain::Error but got ") +           \
                    typeid(mc_ex_).name() + ": " + mc_ex_.what()));            \
        }                                                                      \
        if (!mc_threw_) {                                                      \
            throw ::mctest::TestFailure(::mctest::locationMessage(             \
                __FILE__, __LINE__, "expected machochain::Error from " #expression)); \
        }                                                                      \
    } while (0)
