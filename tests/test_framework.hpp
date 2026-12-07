#pragma once

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace ddsketch_test {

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
        registry().push_back({name, std::move(body)});
    }
};

inline int run_all() {
    int failures = 0;
    for (const TestCase& test : registry()) {
        try {
            test.body();
            std::printf("[ PASS ] %s\n", test.name.c_str());
        } catch (const std::exception& error) {
            ++failures;
            std::printf("[ FAIL ] %s: %s\n", test.name.c_str(),
                        error.what());
        }
    }
    std::printf("\n%d test(s), %d failure(s)\n",
                static_cast<int>(registry().size()), failures);
    return failures == 0 ? 0 : 1;
}

}  // namespace ddsketch_test

#define TEST_CASE(name)                                                    \
    static void name();                                                    \
    static ::ddsketch_test::Registrar registrar_##name(#name, name);       \
    static void name()

#define CHECK(condition)                                                   \
    do {                                                                   \
        if (!(condition)) {                                                \
            throw std::runtime_error(std::string("CHECK failed: ") +      \
                                     #condition + " at " + __FILE__ +     \
                                     ":" + std::to_string(__LINE__));      \
        }                                                                  \
    } while (0)

#define CHECK_THROWS(expression)                                           \
    do {                                                                   \
        bool threw = false;                                                \
        try {                                                              \
            expression;                                                    \
        } catch (const std::exception&) {                                  \
            threw = true;                                                  \
        }                                                                  \
        if (!threw) {                                                      \
            throw std::runtime_error(                                      \
                std::string("expected exception: ") + #expression +       \
                " at " + __FILE__ + ":" + std::to_string(__LINE__));       \
        }                                                                  \
    } while (0)

// Deterministic xorshift64* so tests are reproducible without <random> RNG
// state coupling.
struct XorShift64 {
    explicit XorShift64(std::uint64_t seed) : state(seed) {}

    std::uint64_t next() {
        std::uint64_t x = state;
        x ^= x >> 12;
        x ^= x << 25;
        x ^= x >> 27;
        state = x;
        return x * 0x2545F4914F6CDD1DULL;
    }

    // Uniform double in (0, 1).
    double unit() {
        return static_cast<double>(next() >> 11) /
               static_cast<double>(1ULL << 53);
    }

    std::uint64_t state;
};
