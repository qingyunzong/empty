#pragma once

#include <cstdio>
#include <functional>
#include <stdexcept>
#include <string>
#include <vector>

namespace su_test {

class TestAbort : public std::runtime_error {
public:
    explicit TestAbort(const char* message) : std::runtime_error(message) {}
};

class Runner {
public:
    struct Case {
        std::string name;
        std::function<void()> function;
    };

    static Runner& instance() {
        static Runner runner;
        return runner;
    }

    void add(const char* name, std::function<void()> function) {
        cases_.push_back(Case{name, std::move(function)});
    }

    int run() {
        int failed_cases = 0;
        for (const Case& test_case : cases_) {
            current_failures_ = 0;
            std::printf("[ RUN  ] %s\n", test_case.name.c_str());
            std::fflush(stdout);
            try {
                test_case.function();
            } catch (const TestAbort& error) {
                ++failures_;
                ++current_failures_;
                std::printf("  ABORT: %s\n", error.what());
            } catch (const std::exception& error) {
                ++failures_;
                ++current_failures_;
                std::printf("  UNEXPECTED EXCEPTION: %s\n", error.what());
            } catch (...) {
                ++failures_;
                ++current_failures_;
                std::printf("  UNKNOWN EXCEPTION\n");
            }

            if (current_failures_ == 0) {
                std::printf("[  OK   ] %s\n", test_case.name.c_str());
            } else {
                std::printf("[ FAIL ] %s (%d failure point(s))\n",
                            test_case.name.c_str(), current_failures_);
                ++failed_cases;
            }
            std::fflush(stdout);
        }

        std::printf("\n==== %zu test case(s), %d check(s), %d failed check(s) ====\n",
                    cases_.size(), checks_, failures_);
        return failed_cases == 0 ? 0 : 1;
    }

    int checks() const noexcept { return checks_; }
    int failures() const noexcept { return failures_; }
    void noteCheck() noexcept { ++checks_; }
    void noteFailure() noexcept { ++failures_; ++current_failures_; }

private:
    Runner() = default;
    std::vector<Case> cases_;
    int checks_ = 0;
    int failures_ = 0;
    int current_failures_ = 0;
};

struct Registrar {
    Registrar(const char* name, std::function<void()> function) {
        Runner::instance().add(name, std::move(function));
    }
};

} // namespace su_test

#define SU_CONCAT_IMPL(a, b) a##b
#define SU_CONCAT(a, b) SU_CONCAT_IMPL(a, b)

#define SU_TEST(name)                                                                 \
    static void SU_CONCAT(su_test_body_, name)();                                   \
    static su_test::Registrar SU_CONCAT(su_test_registrar_, name)(                   \
        #name, SU_CONCAT(su_test_body_, name));                                      \
    static void SU_CONCAT(su_test_body_, name)()

#define SU_TEST_MAIN()                                                               \
    int main() { return su_test::Runner::instance().run(); }

#define SU_CHECK(condition)                                                          \
    do {                                                                             \
        ::su_test::Runner::instance().noteCheck();                                   \
        if (!(condition)) {                                                          \
            ::su_test::Runner::instance().noteFailure();                             \
            std::printf("  CHECK FAILED %s:%d: %s\n", __FILE__, __LINE__,           \
                        #condition);                                                 \
        }                                                                            \
    } while (0)

#define SU_REQUIRE(condition)                                                       \
    do {                                                                             \
        const bool su_require_result_ = static_cast<bool>(condition);               \
        ::su_test::Runner::instance().noteCheck();                                   \
        if (!su_require_result_) {                                                  \
            std::printf("  REQUIRE FAILED %s:%d: %s\n", __FILE__, __LINE__,         \
                        #condition);                                                 \
            std::fflush(stdout);                                                     \
            throw ::su_test::TestAbort("requirement failed: " #condition);           \
        }                                                                            \
    } while (0)

#define SU_CHECK_EQ(actual, expected)                                                \
    do {                                                                             \
        const auto su_actual = (actual);                                            \
        const auto su_expected = (expected);                                        \
        ::su_test::Runner::instance().noteCheck();                                   \
        if (!(su_actual == su_expected)) {                                           \
            ::su_test::Runner::instance().noteFailure();                             \
            std::printf("  CHECK_EQ FAILED %s:%d: %s == %s (%lld vs %lld)\n",       \
                        __FILE__, __LINE__, #actual, #expected,                      \
                        static_cast<long long>(su_actual),                          \
                        static_cast<long long>(su_expected));                        \
        }                                                                            \
    } while (0)
