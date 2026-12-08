#pragma once

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <iostream>
#include <set>
#include <sstream>
#include <string>
#include <vector>

namespace lsfs_test {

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
        registry().push_back({name, std::move(fn)});
    }
};

inline int& failureCount() {
    static int count = 0;
    return count;
}

inline int& checkCount() {
    static int count = 0;
    return count;
}

class TestAbort : public std::exception {};

inline void reportFailure(const std::string& message, const char* file,
                          int line) {
    ++failureCount();
    std::printf("    FAIL %s:%d  %s\n", file, line, message.c_str());
}

template <typename T>
inline std::string describeValue(const T& value) {
    std::ostringstream out;
    out << value;
    return out.str();
}

template <typename T>
inline std::string describeValue(const std::vector<T>& value) {
    std::ostringstream out;
    out << "[vector size=" << value.size() << "]";
    return out.str();
}

template <typename T>
inline std::string describeValue(const std::set<T>& value) {
    std::ostringstream out;
    out << "[set size=" << value.size() << "]";
    return out.str();
}

inline void expectTrue(bool condition, const std::string& expression,
                       const char* file, int line) {
    ++checkCount();
    if (!condition) {
        reportFailure("CHECK(" + expression + ")", file, line);
        throw TestAbort();
    }
}

template <typename A, typename B>
inline void expectEq(const A& actual, const B& expected,
                     const std::string& expression, const char* file,
                     int line) {
    ++checkCount();
    if (!(actual == expected)) {
        std::ostringstream out;
        out << expression << "  [actual=" << describeValue(actual)
            << ", expected=" << describeValue(expected) << "]";
        reportFailure(out.str(), file, line);
        throw TestAbort();
    }
}

}  // namespace lsfs_test

#define TEST_CASE(name)                                                          \
    static void test_##name();                                                   \
    static ::lsfs_test::Registrar registrar_##name(#name, test_##name);          \
    static void test_##name()

#define CHECK(cond) \
    ::lsfs_test::expectTrue(static_cast<bool>(cond), #cond, __FILE__, __LINE__)

#define CHECK_EQ(actual, expected) \
    ::lsfs_test::expectEq((actual), (expected), #actual " == " #expected,      \
                          __FILE__, __LINE__)

#define CHECK_NE(actual, expected)                                              \
    do {                                                                         \
        ++::lsfs_test::checkCount();                                            \
        if ((actual) == (expected)) {                                           \
            ::lsfs_test::reportFailure(                                          \
                std::string("CHECK_NE(" #actual ", " #expected ")"),            \
                __FILE__, __LINE__);                                            \
            throw ::lsfs_test::TestAbort();                                     \
        }                                                                        \
    } while (0)

#define LSFS_TEST_MAIN()                                                         \
    int main(int argc, char** argv) {                                            \
        std::string filter = argc > 1 ? argv[1] : "";                           \
        int ran = 0;                                                             \
        int passed = 0;                                                          \
        for (const auto& test : ::lsfs_test::registry()) {                      \
            if (!filter.empty() && test.name.find(filter) == std::string::npos)  \
                continue;                                                        \
            ++ran;                                                                \
            std::printf("[ RUN  ] %s\n", test.name.c_str());                     \
            try {                                                                 \
                test.fn();                                                       \
                ++passed;                                                        \
                std::printf("[  OK  ] %s\n", test.name.c_str());                 \
            } catch (const ::lsfs_test::TestAbort&) {                            \
                std::printf("[ FAIL ] %s (check aborted)\n",                     \
                            test.name.c_str());                                  \
            } catch (const std::exception& ex) {                                 \
                ++::lsfs_test::failureCount();                                   \
                std::printf("[ FAIL ] %s: uncaught exception: %s\n",            \
                            test.name.c_str(), ex.what());                       \
            }                                                                     \
        }                                                                        \
        std::printf("\n%s: %d/%d cases passed, %d checks, %d failures\n",       \
                    ran == passed ? "ALL TESTS PASSED" : "TESTS FAILED",         \
                    passed, ran, ::lsfs_test::checkCount(),                      \
                    ::lsfs_test::failureCount());                                \
        return (ran == passed && ::lsfs_test::failureCount() == 0) ? 0 : 1;     \
    }
