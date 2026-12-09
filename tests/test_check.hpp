#pragma once

#include <cstdlib>
#include <cstdint>
#include <filesystem>
#include <iostream>
#include <span>
#include <stdexcept>
#include <string>
#include <vector>

namespace lve_test {

inline void require_check(bool condition, const char* expression, const char* file, int line) {
  if (!condition) {
    std::cerr << "LVE_CHECK failed: " << expression << " at " << file << ':' << line << '\n';
    throw std::runtime_error(std::string("check failed: ") + expression);
  }
}

#define LVE_REQUIRE(condition) \
  ::lve_test::require_check(static_cast<bool>(condition), #condition, __FILE__, __LINE__)

inline std::filesystem::path test_root() {
  const char* configured = std::getenv("LVE_TEST_ROOT");
  std::filesystem::path root;
  if (configured != nullptr && *configured != '\0') {
    root = configured;
  } else if (const char* tmpdir = std::getenv("TMPDIR"); tmpdir != nullptr && *tmpdir != '\0') {
    root = std::filesystem::path(tmpdir) / "lve-test-root";
  } else {
    root = std::filesystem::path(".") / "lve-test-root";
  }
  std::error_code error;
  std::filesystem::create_directories(root, error);
  return root;
}

inline std::filesystem::path unique_directory(const std::string& name) {
  const std::filesystem::path directory = test_root() / name;
  std::error_code error;
  std::filesystem::remove_all(directory, error);
  std::filesystem::create_directories(directory, error);
  return directory;
}

inline std::uint64_t environment_u64(const char* name, std::uint64_t fallback) {
  const char* value = std::getenv(name);
  if (value == nullptr || *value == '\0') {
    return fallback;
  }
  return static_cast<std::uint64_t>(std::strtoull(value, nullptr, 10));
}

inline std::vector<std::byte> make_pattern(std::uint64_t key, std::size_t size) {
  std::vector<std::byte> result(size);
  for (std::size_t index = 0; index < size; ++index) {
    std::uint64_t value = key + static_cast<std::uint64_t>(index) * 0x9E3779B97F4A7C15ULL;
    value ^= value >> 30;
    value *= 0xBF58476D1CE4E5B9ULL;
    value ^= value >> 27;
    value *= 0x94D049BB133111EBULL;
    value ^= value >> 31;
    result[index] = static_cast<std::byte>(value & 0xFFU);
  }
  return result;
}

inline bool matches_pattern(std::uint64_t key, std::span<const std::byte> data) {
  const std::vector<std::byte> expected = make_pattern(key, data.size());
  return data.size() == expected.size() &&
         std::equal(data.begin(), data.end(), expected.begin());
}

}  // namespace lve_test
