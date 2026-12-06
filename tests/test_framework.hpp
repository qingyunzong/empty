#pragma once

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <string>
#include <vector>

namespace tf {

struct TestCase {
  std::string name;
  std::function<void()> fn;
};

inline std::vector<TestCase>& registry() {
  static std::vector<TestCase> tests;
  return tests;
}

inline std::atomic<int>& failures() {
  static std::atomic<int> f{0};
  return f;
}

struct Registrar {
  Registrar(const std::string& name, std::function<void()> fn) {
    registry().push_back({name, std::move(fn)});
  }
};

inline void check(bool cond, const char* expr, const char* file, int line) {
  if (!cond) {
    std::fprintf(stderr, "FAIL %s:%d: %s\n", file, line, expr);
    ++failures();
  }
}

inline int run_all() {
  for (const TestCase& tc : registry()) {
    const int before = failures().load();
    std::printf("[ RUN  ] %s\n", tc.name.c_str());
    tc.fn();
    std::printf(failures().load() == before ? "[  OK  ] %s\n"
                                            : "[ FAIL ] %s\n",
                tc.name.c_str());
  }
  std::printf("\n%zu tests, %d failure(s)\n", registry().size(),
              failures().load());
  return failures().load() == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}

}  // namespace tf

#define TF_CHECK(cond) tf::check(static_cast<bool>(cond), #cond, __FILE__, __LINE__)
#define TF_REQUIRE(cond)                                                      \
  do {                                                                        \
    tf::check(static_cast<bool>(cond), #cond, __FILE__, __LINE__);            \
    if (!(cond)) return;                                                      \
  } while (0)

#define TF_TEST(name)                                                         \
  static void name();                                                         \
  static tf::Registrar reg_##name(#name, name);                               \
  static void name()
