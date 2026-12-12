#pragma once

#include <cstddef>
#include <cstdint>
#include <chrono>
#include <filesystem>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace metric_downsample {

inline constexpr std::int64_t kNanosecond = 1'000'000'000LL;
inline constexpr std::int64_t kMicrosecond = 1'000LL;
inline constexpr std::int64_t kMillisecond = 1'000'000LL;

enum class TimeGranularity : std::int64_t {
  Second = kNanosecond,
  Minute = 60 * kNanosecond,
  FiveMinutes = 5 * 60 * kNanosecond,
  Hour = 60 * 60 * kNanosecond,
};

struct Point {
  std::string metric;
  std::int64_t timestamp_ns = 0;
  double value = 0.0;
};

struct Aggregate {
  std::string metric;
  std::int64_t bucket_start_ns = 0;
  std::int64_t bucket_end_ns = 0;
  std::uint64_t count = 0;
  double sum = 0.0;
  double min = 0.0;
  double max = 0.0;
  double last = 0.0;
  std::int64_t last_timestamp_ns = 0;
};

struct StoreConfig {
  std::filesystem::path data_dir;
  std::uint64_t raw_segment_bytes = 4ULL * 1024ULL * 1024ULL;
  std::vector<std::int64_t> tier_durations_ns = {
      kNanosecond,
      60 * kNanosecond,
      5 * 60 * kNanosecond,
      60 * 60 * kNanosecond,
  };
  bool background_archive = true;
  std::chrono::milliseconds archive_interval{250};
};

struct StoreStats {
  std::uint64_t write_count = 0;
  std::uint64_t write_failure_count = 0;
  std::uint64_t raw_segment_count = 0;
  std::uint64_t live_raw_bytes = 0;
  std::uint64_t raw_points_in_live_segments = 0;
  std::uint64_t rollup_file_count = 0;
  std::uint64_t rollup_record_count = 0;
  std::uint64_t rollup_bytes = 0;
  std::uint64_t archive_job_count = 0;
  std::uint64_t archived_segment_count = 0;
  std::uint64_t archived_point_count = 0;
};

class MetricStore {
 public:
  static std::unique_ptr<MetricStore> open(const StoreConfig& config);

  ~MetricStore();

  MetricStore(const MetricStore&) = delete;
  MetricStore& operator=(const MetricStore&) = delete;
  MetricStore(MetricStore&&) = delete;
  MetricStore& operator=(MetricStore&&) = delete;

  bool write(std::string_view metric, std::int64_t timestamp_ns, double value);
  std::size_t write_batch(std::span<const Point> points);

  std::vector<Aggregate> query(
      std::string_view metric,
      std::int64_t start_ns,
      std::int64_t end_ns,
      std::int64_t bucket_ns) const;

  std::vector<Aggregate> query(
      std::string_view metric,
      std::int64_t start_ns,
      std::int64_t end_ns,
      TimeGranularity granularity) const;

  void archive_and_cleanup();
  void wait_for_background_archive();
  void sync();
  StoreStats stats() const;
  void close();

 private:
  class Impl;
  explicit MetricStore(std::unique_ptr<Impl> impl);
  std::unique_ptr<Impl> impl_;
};

}  // namespace metric_downsample
