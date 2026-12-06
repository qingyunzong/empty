#ifndef BCFS_TEST_FRAMEWORK_H
#define BCFS_TEST_FRAMEWORK_H

#include <cstdio>
#include <functional>
#include <stdexcept>
#include <string>
#include <vector>

namespace bcfs::test {

struct TestCase {
    std::string name;
    std::function<void()> fn;
};

inline std::vector<TestCase>& registry() {
    static std::vector<TestCase> tests;
    return tests;
}

struct Registrar {
    Registrar(const char* name, std::function<void()> fn) {
        registry().push_back(TestCase{name, std::move(fn)});
    }
};

inline int run_all(int argc, char** argv) {
    std::string filter = argc > 1 ? argv[1] : "";
    int failed = 0;
    for (const TestCase& tc : registry()) {
        if (!filter.empty() && tc.name.find(filter) == std::string::npos) {
            continue;
        }
        try {
            tc.fn();
            std::printf("[ PASS ] %s\n", tc.name.c_str());
        } catch (const std::exception& ex) {
            ++failed;
            std::printf("[ FAIL ] %s: %s\n", tc.name.c_str(), ex.what());
        }
    }
    std::printf("\n%d test(s), %d failure(s)\n",
                static_cast<int>(registry().size()), failed);
    return failed == 0 ? 0 : 1;
}

[[noreturn]] inline void fail(const std::string& msg, const char* file,
                              int line) {
    throw std::runtime_error(std::string(file) + ":" + std::to_string(line) +
                             ": " + msg);
}

}  // namespace bcfs::test

#define TEST_CASE(name)                                                    \
    static void name();                                                    \
    static ::bcfs::test::Registrar registrar_##name(#name, name);          \
    static void name()

#define CHECK(cond)                                                    \
    do {                                                               \
        if (!(cond)) {                                                 \
            ::bcfs::test::fail("CHECK failed: " #cond, __FILE__,       \
                               __LINE__);                              \
        }                                                              \
    } while (0)

#define CHECK_EQ(a, b)                                                         \
    do {                                                                       \
        auto va__ = (a);                                                       \
        auto vb__ = (b);                                                       \
        if (!(va__ == vb__)) {                                                 \
            ::bcfs::test::fail("CHECK_EQ failed: " #a " == " #b, __FILE__,    \
                               __LINE__);                                      \
        }                                                                      \
    } while (0)

#endif  // BCFS_TEST_FRAMEWORK_H
