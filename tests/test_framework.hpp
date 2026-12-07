#pragma once

#include <cstdio>
#include <string>

namespace cdtest {

inline int g_checks = 0;
inline int g_failures = 0;

inline void check(bool condition, const char* expression, const char* file, int line) {
  ++g_checks;
  if (!condition) {
    ++g_failures;
    std::fprintf(stderr, "CHECK FAILED %s:%d: %s\n", file, line, expression);
  }
}

inline int summary() {
  std::printf("checks=%d failures=%d\n", g_checks, g_failures);
  return g_failures == 0 ? 0 : 1;
}

}  // namespace cdtest

#define CD_CHECK(condition) \
  ::cdtest::check(static_cast<bool>(condition), #condition, __FILE__, __LINE__)

#define CD_REQUIRE(condition)                                  \
  do {                                                         \
    CD_CHECK(condition);                                       \
    if (!(condition)) {                                       \
      return;                                                 \
    }                                                         \
  } while (0)
