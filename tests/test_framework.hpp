#ifndef METACSUM_TEST_FRAMEWORK_HPP
#define METACSUM_TEST_FRAMEWORK_HPP

#include <cstdio>
#include <string>

namespace metacsum::test {

struct Registry {
    int checks = 0;
    int failures = 0;
    const char* current = "";
};

inline Registry& registry() {
    static Registry instance;
    return instance;
}

inline void begin_suite(const char* name) {
    registry().current = name;
    std::printf("[ RUN  ] %s\n", name);
}

inline bool finish_suite() {
    return registry().failures == 0;
}

inline void record(bool condition, const char* expr, const char* file,
                   int line) {
    ++registry().checks;
    if (!condition) {
        ++registry().failures;
        std::printf("  FAIL %s:%d: %s (in %s)\n", file, line, expr,
                    registry().current);
    }
}

template <typename A, typename B>
inline void record_eq(const A& a, const B& b, const char* expr_a,
                      const char* expr_b, const char* file, int line) {
    ++registry().checks;
    if (!(a == b)) {
        ++registry().failures;
        std::printf(
            "  FAIL %s:%d: %s == %s evaluated to %llu vs %llu (in %s)\n",
            file, line, expr_a, expr_b,
            static_cast<unsigned long long>(a),
            static_cast<unsigned long long>(b), registry().current);
    }
}

}  // namespace metacsum::test

#define CHECK(cond) \
    ::metacsum::test::record((cond), #cond, __FILE__, __LINE__)

#define CHECK_EQ(a, b) \
    ::metacsum::test::record_eq((a), (b), #a, #b, __FILE__, __LINE__)

#define RUN_SUITE(name)                                          \
    do {                                                         \
        ::metacsum::test::begin_suite(#name);                    \
        name();                                                  \
    } while (0)

#define TEST_SUITE(name) void name()

#define TEST_MAIN_BEGIN() int main() {
#define TEST_MAIN_END()                                              \
    auto& reg = ::metacsum::test::registry();                       \
    std::printf("\n%d checks, %d failures\n", reg.checks,           \
                reg.failures);                                      \
    return reg.failures == 0 ? 0 : 1;                               \
    }

#endif
