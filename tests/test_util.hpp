#pragma once

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <dirent.h>
#include <functional>
#include <string>
#include <unistd.h>
#include <vector>

struct TestCase {
    const char* name;
    std::function<void()> fn;
};

inline std::vector<TestCase>& registry() {
    static std::vector<TestCase> tests;
    return tests;
}

struct Registrar {
    Registrar(const char* name, std::function<void()> fn) {
        registry().push_back({name, std::move(fn)});
    }
};

#define TEST(name)                                                             \
    static void name();                                                        \
    static Registrar registrar_##name(#name, name);                            \
    static void name()

#define CHECK(cond)                                                            \
    do {                                                                       \
        if (!(cond)) {                                                         \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__,       \
                         #cond);                                               \
            std::abort();                                                      \
        }                                                                      \
    } while (0)

#define CHECK_EQ(a, b) CHECK((a) == (b))

inline std::string uniqueDir(const char* tag) {
    const char* base = std::getenv("TMPDIR");
    std::string root = base ? base : "/tmp";
    root += "/segdir-test-";
    root += tag;
    root += "-";
    root += std::to_string(static_cast<long long>(
        std::chrono::steady_clock::now().time_since_epoch().count()));
    root += "-";
    root += std::to_string(::getpid());
    return root;
}

inline std::vector<std::string> detailList(const std::string& dir) {
    std::vector<std::string> out;
    DIR* d = opendir(dir.c_str());
    if (!d) return out;
    while (dirent* e = readdir(d))
        if (e->d_name[0] != '.') out.emplace_back(e->d_name);
    closedir(d);
    return out;
}
