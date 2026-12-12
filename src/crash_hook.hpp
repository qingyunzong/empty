#pragma once

#include <cstdlib>
#include <cstring>

#if defined(MD_ENABLE_CRASH_HOOKS)
#include <unistd.h>
#include <cstdio>
#include <signal.h>

namespace metric_downsample::test_support {

inline void crash_point(const char* point) {
  const char* requested = std::getenv("MD_CRASH_POINT");
  if (requested == nullptr || std::strcmp(requested, point) != 0) {
    return;
  }
  std::fprintf(stderr, "[crash-hook] SIGKILL at %s\n", point);
  std::fflush(stderr);
  ::kill(::getpid(), SIGKILL);
  std::abort();
}

}  // namespace metric_downsample::test_support
#else
namespace metric_downsample::test_support {

inline void crash_point(const char*) {}

}  // namespace metric_downsample::test_support
#endif
