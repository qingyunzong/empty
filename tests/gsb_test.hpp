#pragma once

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

namespace gsb_test {

struct TestCase {
  const char* name;
  void (*fn)();
};

inline std::vector<TestCase>& test_cases() {
  static std::vector<TestCase> cases;
  return cases;
}

inline int& failure_count() {
  static int count = 0;
  return count;
}

inline int& check_count() {
  static int count = 0;
  return count;
}

struct Registrar {
  Registrar(const char* name, void (*fn)()) {
    test_cases().push_back({name, fn});
  }
};

inline void report_failure(const char* file, int line, const std::string& message) {
  ++failure_count();
  std::cerr << "    [FAIL] " << file << ':' << line << " " << message << '\n';
}

inline int run_all() {
  int passed = 0;
  for (const TestCase& test : test_cases()) {
    std::cout << "[ RUN  ] " << test.name << '\n';
    const int before = failure_count();
    try {
      test.fn();
    } catch (const std::exception& ex) {
      report_failure("<test-case>", 0,
                      std::string("uncaught exception: ") + ex.what());
    } catch (...) {
      report_failure("<test-case>", 0, "uncaught unknown exception");
    }
    if (failure_count() == before) {
      ++passed;
      std::cout << "[  OK  ] " << test.name << '\n';
    } else {
      std::cout << "[ FAILED ] " << test.name << '\n';
    }
  }
  std::cout << "\n" << passed << '/' << test_cases().size()
            << " test cases passed; " << check_count() << " checks; "
            << failure_count() << " failures\n";
  return failure_count() == 0 ? 0 : 1;
}

// Unique writable directory under $TMPDIR (the shared /tmp is unavailable in
// the target sandbox), falling back to the current working directory.
inline std::filesystem::path make_test_dir(const std::string& case_name) {
  const char* tmpdir = std::getenv("TMPDIR");
  std::filesystem::path root =
      (tmpdir != nullptr && *tmpdir != '\0') ? std::filesystem::path(tmpdir)
                                              : std::filesystem::path(".");
  static std::atomic<unsigned long long> sequence{0};
  const auto now_ns =
      std::chrono::steady_clock::now().time_since_epoch().count();
  std::filesystem::path dir =
      root / ("gsb_" + case_name + "_" + std::to_string(now_ns) + '_' +
              std::to_string(sequence.fetch_add(1, std::memory_order_relaxed)));
  std::error_code ec;
  std::filesystem::create_directories(dir, ec);
  return dir;
}

struct TempDir {
  std::filesystem::path path;
  bool keep = false;
  explicit TempDir(const std::string& case_name)
      : path(make_test_dir(case_name)) {
    keep = (std::getenv("GSB_KEEP_TMP") != nullptr);
  }
  ~TempDir() {
    if (!keep) {
      std::error_code ec;
      std::filesystem::remove_all(path, ec);
    }
  }
};

}  // namespace gsb_test

#define GSB_TEST(name)                                                            \
  static void gsb_test_fn_##name();                                              \
  static ::gsb_test::Registrar gsb_registrar_##name(#name, &gsb_test_fn_##name); \
  static void gsb_test_fn_##name()

#define GSB_MAIN() int main() { return ::gsb_test::run_all(); }

#define REQUIRE(cond)                                                            \
  do {                                                                           \
    ++::gsb_test::check_count();                                                 \
    if (!(cond)) {                                                               \
      ::gsb_test::report_failure(__FILE__, __LINE__,                             \
                                  std::string("REQUIRE(" #cond ") failed"));     \
      return;                                                                    \
    }                                                                            \
  } while (0)

#define CHECK(cond)                                                              \
  do {                                                                           \
    ++::gsb_test::check_count();                                                 \
    if (!(cond)) {                                                               \
      ::gsb_test::report_failure(__FILE__, __LINE__,                             \
                                  std::string("CHECK(" #cond ") failed"));      \
    }                                                                            \
  } while (0)

#define REQUIRE_EQ(a, b)                                                         \
  do {                                                                           \
    auto gsb_lhs = (a);                                                          \
    auto gsb_rhs = (b);                                                          \
    ++::gsb_test::check_count();                                                 \
    if (!(gsb_lhs == gsb_rhs)) {                                                 \
      std::ostringstream gsb_os;                                                 \
      gsb_os << "REQUIRE_EQ(" #a ", " #b ") failed: " << gsb_lhs << " != "      \
             << gsb_rhs;                                                         \
      ::gsb_test::report_failure(__FILE__, __LINE__, gsb_os.str());              \
      return;                                                                    \
    }                                                                            \
  } while (0)
