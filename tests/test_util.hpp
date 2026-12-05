#pragma once

#include <atomic>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <iostream>
#include <string>
#include <vector>

#include "mini_blobdb/blobdb.hpp"

namespace mini_blobdb {
namespace test {

// Deterministic manual clock for TTL-related tests.
class FakeClock final : public Clock {
 public:
  explicit FakeClock(std::uint64_t start_ms = 1000000ULL)
      : now_ms_(start_ms) {}

  std::uint64_t NowMillis() const override { return now_ms_; }
  void Advance(std::uint64_t delta_ms) { now_ms_ += delta_ms; }
  void Set(std::uint64_t value_ms) { now_ms_ = value_ms; }

 private:
  std::uint64_t now_ms_;
};

class TestRegistry {
 public:
  struct TestCase {
    std::string name;
    std::function<void()> fn;
  };

  static TestRegistry& Instance() {
    static TestRegistry registry;
    return registry;
  }

  void Add(std::string name, std::function<void()> fn) {
    tests_.push_back(TestCase{std::move(name), std::move(fn)});
  }

  int RunAll() {
    int failures = 0;
    for (const auto& test : tests_) {
      try {
        test.fn();
        std::cout << "[ PASS ] " << test.name << '\n';
      } catch (const std::exception& ex) {
        ++failures;
        std::cout << "[ FAIL ] " << test.name << ": " << ex.what() << '\n';
      } catch (...) {
        ++failures;
        std::cout << "[ FAIL ] " << test.name << ": unknown exception\n";
      }
    }
    std::cout << tests_.size() - failures << '/' << tests_.size()
              << " tests passed\n";
    return failures == 0 ? 0 : 1;
  }

 private:
  std::vector<TestCase> tests_;
};

struct TestRegistrar {
  TestRegistrar(const std::string& name, std::function<void()> fn) {
    TestRegistry::Instance().Add(name, std::move(fn));
  }
};

// Self-cleaning temporary directory rooted at $TMPDIR.
class TempDir {
 public:
  TempDir() {
    const char* env = std::getenv("TMPDIR");
    std::filesystem::path base =
        env != nullptr ? std::filesystem::path(env)
                       : std::filesystem::path("/tmp");
    static std::atomic<int> counter{0};
    path_ = base / ("mini_blobdb_test_" +
                    std::to_string(static_cast<long long>(
                        std::hash<std::string>{}(
                            std::to_string(counter.fetch_add(1)) +
                            std::to_string(reinterpret_cast<std::uintptr_t>(
                                this))))));
    std::filesystem::create_directories(path_);
  }

  ~TempDir() {
    std::error_code error;
    std::filesystem::remove_all(path_, error);
  }

  TempDir(const TempDir&) = delete;
  TempDir& operator=(const TempDir&) = delete;

  const std::filesystem::path& path() const { return path_; }
  std::string str() const { return path_.string(); }

 private:
  std::filesystem::path path_;
};

}  // namespace test
}  // namespace mini_blobdb

#define TEST_CASE(name)                                                  \
  static void name();                                                    \
  static ::mini_blobdb::test::TestRegistrar registrar_##name(           \
      #name, name);                                                      \
  static void name()

#define EXPECT_TRUE(condition)                                         \
  do {                                                                 \
    if (!(condition)) {                                                \
      throw std::runtime_error(std::string("EXPECT_TRUE failed: ") +   \
                               #condition + " at " + __FILE__ + ":" +  \
                               std::to_string(__LINE__));              \
    }                                                                  \
  } while (0)

#define EXPECT_FALSE(condition) EXPECT_TRUE(!(condition))

#define EXPECT_EQ(a, b)                                                  \
  do {                                                                   \
    auto lhs = (a);                                                      \
    auto rhs = (b);                                                      \
    if (!(lhs == rhs)) {                                                 \
      throw std::runtime_error(std::string("EXPECT_EQ failed: ") +       \
                               #a " == " #b " at " + __FILE__ + ":" +   \
                               std::to_string(__LINE__));                \
    }                                                                    \
  } while (0)

#define EXPECT_OK(status)                                               \
  do {                                                                  \
    auto s = (status);                                                  \
    if (!s.ok()) {                                                      \
      throw std::runtime_error(std::string("EXPECT_OK failed: ") +      \
                               s.ToString() + " at " + __FILE__ +      \
                               ":" + std::to_string(__LINE__));         \
    }                                                                   \
  } while (0)

#define EXPECT_STATUS(expected_code, status)                            \
  do {                                                                  \
    auto s = (status);                                                  \
    if (s.code() != (expected_code)) {                                  \
      throw std::runtime_error(std::string("EXPECT_STATUS failed: ") +  \
                               s.ToString() + " at " + __FILE__ +      \
                               ":" + std::to_string(__LINE__));         \
    }                                                                   \
  } while (0)
