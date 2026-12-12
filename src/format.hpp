#pragma once

#include <bit>
#include <cstddef>
#include <cstdint>
#include <type_traits>

namespace metric_downsample::format {

inline constexpr std::uint32_t kRawMagic = 0x31544D52U;
inline constexpr std::uint32_t kMetaMagic = 0x4154454DU;
inline constexpr std::uint32_t kCommitMagic = 0x54494D43U;
inline constexpr std::uint32_t kRollupMagic = 0x524C4452U;

inline constexpr std::uint32_t kFormatVersion = 1U;

struct RawFrameHeader {
  std::uint32_t magic;
  std::uint32_t payload_size;
  std::uint32_t payload_crc32;
  std::uint32_t flags;
};

struct RawPayload {
  std::uint64_t sequence;
  std::uint64_t metric_id;
  std::int64_t timestamp_ns;
  double value;
};

static_assert(sizeof(RawFrameHeader) == 16);
static_assert(sizeof(RawPayload) == 32);
static_assert(std::is_standard_layout_v<RawPayload>);
static_assert(std::endian::native == std::endian::little);

inline constexpr std::size_t kRawFrameSize =
    sizeof(RawFrameHeader) + sizeof(RawPayload);

struct RollupRecord {
  std::uint64_t metric_id;
  std::int64_t bucket_start_ns;
  std::uint64_t count;
  double sum;
  double min;
  double max;
  double last;
  std::int64_t last_timestamp_ns;
  std::uint32_t crc32;
  std::uint32_t reserved;
};

static_assert(sizeof(RollupRecord) == 72);
static_assert(offsetof(RollupRecord, crc32) == 64);

struct RollupFileHeader {
  std::uint32_t magic;
  std::uint32_t version;
  std::uint32_t header_size;
  std::uint32_t record_size;
  std::uint64_t job_id;
  std::int64_t granularity_ns;
  std::uint64_t record_count;
  std::uint32_t header_crc32;
  std::uint32_t reserved;
};

static_assert(sizeof(RollupFileHeader) == 48);

struct FrameHeader {
  std::uint32_t magic;
  std::uint32_t payload_size;
  std::uint32_t payload_crc32;
  std::uint32_t flags;
};

static_assert(sizeof(FrameHeader) == 16);

}  // namespace metric_downsample::format
