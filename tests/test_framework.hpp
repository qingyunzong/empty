#ifndef SIXLOWPAN_TEST_FRAMEWORK_HPP
#define SIXLOWPAN_TEST_FRAMEWORK_HPP

#include <cstdio>
#include <string>

namespace sixlowpan::test {

struct Registry {
    int checks = 0;
    int failures = 0;
    const char* currentTest = "";

    static Registry& instance();
    void report(bool condition, const char* expression, const char* file,
                int line);
    int run(void (*suites)(), const char* name);
};

void registerSuite(const char* name, void (*fn)());
int runAll();

}  // namespace sixlowpan::test

#define CHECK(cond)                                                      \
    ::sixlowpan::test::Registry::instance().report(static_cast<bool>(cond), \
                                                   #cond, __FILE__, __LINE__)

#define CHECK_EQ(a, b)                                                   \
    ::sixlowpan::test::Registry::instance().report((a) == (b),            \
                                                   #a " == " #b, __FILE__, __LINE__)

#define TEST_CASE(name)                                                  \
    static void name();                                                  \
    namespace {                                                          \
    struct Registrar##name {                                             \
        Registrar##name() { ::sixlowpan::test::registerSuite(#name, name); } \
    };                                                                   \
    static Registrar##name registrar_##name;                             \
    }                                                                    \
    static void name()

#define RUN_TESTS return ::sixlowpan::test::runAll()

#endif
