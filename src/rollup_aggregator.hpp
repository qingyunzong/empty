#pragma once

#include <algorithm>
#include <cstdint>
#include <limits>
#include <unordered_map>

#include "format.hpp"

namespace metric_downsample {

inline std::int64_t floor_bucket(std::int64_t timestamp_ns,
                                 std::int64_t bucket_ns) {
  std::int64_t quotient = timestamp_ns / bucket_ns;
  std::int64_t remainder = timestamp_ns % bucket_ns;
  if (remainder < 0) {
    --quotient;
  }
  return quotient * bucket_ns;
}

struct RollupKey {
  std::uint64_t metric_id = 0;
  std::int64_t bucket_start_ns = 0;

  bool operator==(const RollupKey& other) const noexcept {
    return metric_id == other.metric_id &&
           bucket_start_ns == other.bucket_start_ns;
  }
};

struct RollupKeyHash {
  std::size_t operator()(const RollupKey& key) const noexcept {
    const std::size_t metric_hash = std::hash<std::uint64_t>{}(key.metric_id);
    const std::size_t bucket_hash =
        std::hash<std::int64_t>{}(key.bucket_start_ns);
    return metric_hash ^
           (bucket_hash + 0x9e3779b97f4a7c15ULL + (metric_hash << 6) +
            (metric_hash >> 2));
  }
};

struct RollupAccumulator {
  std::uint64_t count = 0;
  double sum = 0.0;
  double min = 0.0;
  double max = 0.0;
  double last = 0.0;
  std::int64_t last_timestamp_ns = std::numeric_limits<std::int64_t>::min();
  bool has_value = false;
};

using RollupMap =
    std::unordered_map<RollupKey, RollupAccumulator, RollupKeyHash>;

inline void add_raw_point(RollupAccumulator& accumulator,
                          std::int64_t timestamp_ns, double value) {
  ++accumulator.count;
  accumulator.sum += value;
  if (!accumulator.has_value) {
    accumulator.min = value;
    accumulator.max = value;
    accumulator.last = value;
    accumulator.last_timestamp_ns = timestamp_ns;
    accumulator.has_value = true;
    return;
  }
  accumulator.min = std::min(accumulator.min, value);
  accumulator.max = std::max(accumulator.max, value);
  if (timestamp_ns >= accumulator.last_timestamp_ns) {
    accumulator.last = value;
    accumulator.last_timestamp_ns = timestamp_ns;
  }
}

inline void add_rollup_record(RollupAccumulator& accumulator,
                               const format::RollupRecord& record) {
  accumulator.count += record.count;
  accumulator.sum += record.sum;
  if (!accumulator.has_value) {
    accumulator.min = record.min;
    accumulator.max = record.max;
    accumulator.last = record.last;
    accumulator.last_timestamp_ns = record.last_timestamp_ns;
    accumulator.has_value = true;
    return;
  }
  accumulator.min = std::min(accumulator.min, record.min);
  accumulator.max = std::max(accumulator.max, record.max);
  if (record.last_timestamp_ns >= accumulator.last_timestamp_ns) {
    accumulator.last = record.last;
    accumulator.last_timestamp_ns = record.last_timestamp_ns;
  }
}

inline format::RollupRecord make_rollup_record(
    const RollupKey& key, const RollupAccumulator& accumulator) {
  format::RollupRecord record{};
  record.metric_id = key.metric_id;
  record.bucket_start_ns = key.bucket_start_ns;
  record.count = accumulator.count;
  record.sum = accumulator.sum;
  record.min = accumulator.min;
  record.max = accumulator.max;
  record.last = accumulator.last;
  record.last_timestamp_ns = accumulator.last_timestamp_ns;
  record.crc32 = 0;
  record.reserved = 0;
  return record;
}

}  // namespace metric_downsample
