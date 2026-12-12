#pragma once

#include <cstdint>
#include <filesystem>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <unordered_map>

#include "file_util.hpp"

namespace metric_downsample {

struct TransparentStringHash {
  using is_transparent = void;
  std::size_t operator()(std::string_view value) const noexcept {
    return std::hash<std::string_view>{}(value);
  }
};

class MetricCatalog {
 public:
  explicit MetricCatalog(const std::filesystem::path& log_path);

  std::uint64_t get_or_create_id(std::string_view name);
  bool try_get_id(std::string_view name, std::uint64_t& metric_id) const;
  std::size_t size() const;
  void sync();

 private:
  void recover();
  void append_metric(std::uint64_t metric_id, std::string_view name);

  mutable std::shared_mutex mutex_;
  std::unordered_map<std::string, std::uint64_t, TransparentStringHash,
                     std::equal_to<>>
      by_name_;
  std::unordered_map<std::uint64_t, std::string> by_id_;
  std::uint64_t next_id_ = 1;
  file_util::Fd log_fd_;
  std::uint64_t log_end_offset_ = 0;
};

}  // namespace metric_downsample
