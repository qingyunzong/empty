#pragma once

#include <cstdio>
#include <cstdlib>
#include <string>
#include <string_view>
#include <vector>

namespace mdvtest {

struct TestCase {
    std::string name;
    void (*fn)();
};

inline std::vector<TestCase>& registry() {
    static std::vector<TestCase> cases;
    return cases;
}

struct Registrar {
    Registrar(std::string_view name, void (*fn)()) {
        registry().push_back({std::string(name), fn});
    }
};

inline int run_all() {
    int failed = 0;
    for (const TestCase& test : registry()) {
        std::printf("[ RUN      ] %s\n", test.name.c_str());
        test.fn();
        std::printf("[       OK ] %s\n", test.name.c_str());
    }
    std::printf("\n%zu tests, %d failure(s)\n", registry().size(), failed);
    return failed == 0 ? 0 : 1;
}

} // namespace mdvtest

#define MDV_TEST(name)                                                        \
    static void mdv_test_##name();                                             \
    static ::mdvtest::Registrar mdv_reg_##name(#name, &mdv_test_##name);      \
    static void mdv_test_##name()

#define MDV_REQUIRE(cond)                                                     \
    do {                                                                      \
        if (!(cond)) {                                                        \
            std::fprintf(stderr, "REQUIRE failed: %s (%s:%d)\n", #cond,      \
                         __FILE__, __LINE__);                                 \
            std::abort();                                                     \
        }                                                                     \
    } while (0)

#define MDV_REQUIRE_EQ(a, b)                                                  \
    do {                                                                      \
        if (!((a) == (b))) {                                                  \
            std::fprintf(stderr, "REQUIRE_EQ failed: %s == %s (%s:%d)\n",    \
                         #a, #b, __FILE__, __LINE__);                         \
            std::abort();                                                     \
        }                                                                     \
    } while (0)
