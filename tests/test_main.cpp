#include "image_builder.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <random>
#include <span>
#include <vector>

namespace {

int g_failures = 0;

#define CHECK(condition)                                                     \
  do {                                                                       \
    if (!(condition)) {                                                      \
      std::fprintf(stderr, "CHECK failed at %s:%d: %s\n", __FILE__, __LINE__, \
                   #condition);                                              \
      ++g_failures;                                                          \
    }                                                                        \
  } while (false)

#define CHECK_OFFSET(actual, expected)                                       \
  do {                                                                       \
    const auto actual_value = (actual);                                      \
    const auto expected_value = (expected);                                  \
    if (actual_value != expected_value) {                                    \
      std::fprintf(stderr, "offset mismatch at %s:%d: got %llu, want %llu\n", \
                   __FILE__, __LINE__,                                      \
                   static_cast<unsigned long long>(actual_value),            \
                   static_cast<unsigned long long>(expected_value));         \
      ++g_failures;                                                          \
    }                                                                        \
  } while (false)

using fwimg::ErrorCode;
using fwimg::FeedStatus;
using fwimg::kNoPartition;
using fwimg::Result;

constexpr std::size_t kConservativeRangeBytes = 64;
constexpr std::size_t kConservativePeakBytes =
    sizeof(fwimg::Parser) + fwimg::kMaxPartitionTableBytes +
    static_cast<std::size_t>(fwimg::kMaxPartitions) *
        sizeof(fwimg::PartitionInfo) +
    (static_cast<std::size_t>(fwimg::kMaxPartitions) * 2 + 4) *
        kConservativeRangeBytes +
    static_cast<std::size_t>(fwimg::kMaxPartitions) * 8;
static_assert(kConservativePeakBytes < fwimg::kMemoryBudgetBytes,
              "parser peak working set must stay below 2 MiB");

bool same_error(const fwimg::Error& lhs, const fwimg::Error& rhs) {
  return lhs.code == rhs.code && lhs.offset == rhs.offset &&
         lhs.field_offset == rhs.field_offset &&
         lhs.partition_index == rhs.partition_index;
}

bool same_result(const Result& lhs, const Result& rhs) {
  if (lhs.complete != rhs.complete || lhs.ok() != rhs.ok() ||
      !same_error(lhs.error, rhs.error)) {
    return false;
  }
  if (!lhs.ok()) {
    return true;
  }
  const auto& a = lhs.image;
  const auto& b = rhs.image;
  if (a.flags != b.flags || a.total_size != b.total_size ||
      a.partition_table_offset != b.partition_table_offset ||
      a.partition_table_size != b.partition_table_size ||
      a.hash_region_offset != b.hash_region_offset ||
      a.hash_region_size != b.hash_region_size ||
      a.generation != b.generation || a.minimum_version != b.minimum_version ||
      a.signature_offset != b.signature_offset ||
      a.signature_size != b.signature_size ||
      a.header_crc32c != b.header_crc32c ||
      a.partitions.size() != b.partitions.size()) {
    return false;
  }
  for (std::size_t i = 0; i < a.partitions.size(); ++i) {
    const auto& p = a.partitions[i];
    const auto& q = b.partitions[i];
    if (p.id != q.id || p.flags != q.flags || p.offset != q.offset ||
        p.size != q.size || p.hash_offset != q.hash_offset ||
        p.hash_size != q.hash_size || p.version != q.version) {
      return false;
    }
  }
  return true;
}

Result feed_chunks(const std::vector<std::byte>& bytes,
                   const std::vector<std::size_t>& chunks) {
  fwimg::Parser parser;
  std::size_t position = 0;
  for (const std::size_t chunk : chunks) {
    const std::size_t take = std::min(chunk, bytes.size() - position);
    if (parser.feed(std::span<const std::byte>(bytes).subspan(position, take)) ==
        FeedStatus::error) {
      position += take;
      break;
    }
    position += take;
    if (position == bytes.size()) {
      break;
    }
  }
  if (!parser.failed()) {
    parser.finish();
  }
  return parser.result();
}

Result feed_fixed_chunks(const std::vector<std::byte>& bytes,
                         std::size_t chunk_size) {
  fwimg::Parser parser;
  for (std::size_t position = 0; position < bytes.size();) {
    const std::size_t take = std::min(chunk_size, bytes.size() - position);
    if (parser.feed(std::span<const std::byte>(bytes).subspan(position, take)) ==
        FeedStatus::error) {
      break;
    }
    position += take;
  }
  if (!parser.failed()) {
    parser.finish();
  }
  return parser.result();
}

void check_chunk_equivalence(const std::vector<std::byte>& bytes) {
  const Result reference = fwimg::parse(bytes);
  for (const std::size_t size :
       {std::size_t{1}, std::size_t{2}, std::size_t{3}, std::size_t{5},
        std::size_t{7}, std::size_t{13}, std::size_t{31}, std::size_t{64},
        std::size_t{127}, std::size_t{128}, std::size_t{129},
        std::size_t{1024}}) {
    const Result chunked = feed_fixed_chunks(bytes, size);
    if (!same_result(reference, chunked)) {
      std::fprintf(stderr, "chunk equivalence failed for chunk=%zu\n", size);
      ++g_failures;
    }
  }

  std::mt19937 rng(0x5EED1234u);
  for (int iteration = 0; iteration < 24; ++iteration) {
    std::vector<std::size_t> chunks;
    std::size_t remaining = bytes.size();
    while (remaining != 0) {
      const std::size_t take = std::min<std::size_t>(
          remaining, 1u + (rng() % 37u));
      chunks.push_back(take);
      remaining -= take;
    }
    const Result chunked = feed_chunks(bytes, chunks);
    if (!same_result(reference, chunked)) {
      std::fprintf(stderr, "random chunk equivalence failed (iteration %d)\n",
                   iteration);
      ++g_failures;
    }
  }
}

void expect_error(const std::vector<std::byte>& bytes, ErrorCode code,
                  std::uint64_t offset, std::uint64_t field_offset,
                  std::uint32_t partition_index = kNoPartition) {
  const Result result = fwimg::parse(bytes);
  CHECK(!result.ok());
  CHECK(result.error.code == code);
  CHECK_OFFSET(result.error.offset, offset);
  CHECK_OFFSET(result.error.field_offset, field_offset);
  if (result.error.partition_index != partition_index) {
    std::fprintf(stderr, "partition index mismatch: got %u, want %u\n",
                 result.error.partition_index, partition_index);
    ++g_failures;
  }
  check_chunk_equivalence(bytes);
}

testfw::BuiltImage default_image() {
  testfw::ImageSpec spec;
  spec.parts = {
      testfw::PartSpec{7, fwimg::kPartitionFlagBootable |
                              fwimg::kPartitionFlagReadOnly |
                              fwimg::kPartitionFlagSigned,
                       257, 32, 3},
      testfw::PartSpec{9, fwimg::kPartitionFlagReadOnly |
                              fwimg::kPartitionFlagSigned,
                       511, 32, 2},
      testfw::PartSpec{11, fwimg::kPartitionFlagCompressed |
                               fwimg::kPartitionFlagSigned,
                       128, 32, 1},
  };
  return testfw::build_image(spec);
}

void test_valid_image() {
  const testfw::BuiltImage image = default_image();
  const Result result = fwimg::parse(image.bytes);
  CHECK(result.ok());
  CHECK(result.complete);
  CHECK(!result.error);
  CHECK_OFFSET(result.image.total_size, image.total_size);
  CHECK(result.image.flags ==
        (fwimg::kFlagRollbackAllowed | fwimg::kFlagSigned));
  CHECK(result.image.generation == 5);
  CHECK(result.image.minimum_version == 3);
  CHECK(result.image.partitions.size() == image.parts.size());
  for (std::size_t i = 0; i < image.parts.size(); ++i) {
    CHECK(result.image.partitions[i].id == image.parts[i].id);
    CHECK(result.image.partitions[i].offset == image.parts[i].data_offset);
    CHECK(result.image.partitions[i].size == image.parts[i].data_size);
    CHECK(result.image.partitions[i].hash_offset ==
          image.parts[i].hash_offset);
    CHECK(result.image.partitions[i].hash_size == image.parts[i].hash_size);
  }
  check_chunk_equivalence(image.bytes);

  fwimg::Parser parser;
  const FeedStatus first = parser.feed(image.bytes);
  CHECK(first == FeedStatus::complete);
  CHECK(parser.feed({}) == FeedStatus::complete);
  const Result after_empty = parser.result();
  CHECK(after_empty.ok());

  const FeedStatus extra = parser.feed(std::span<const std::byte>(
      image.bytes.data(), 1));
  CHECK(extra == FeedStatus::error);
  CHECK(parser.error().code == ErrorCode::trailing_data);
  CHECK_OFFSET(parser.error().offset, image.total_size);
}

void test_truncation_and_trailing() {
  const testfw::BuiltImage image = default_image();

  for (const std::size_t length : {std::size_t{0}, std::size_t{1},
                                   std::size_t{8}, std::size_t{64},
                                   std::size_t{127}}) {
    std::vector<std::byte> truncated(image.bytes.begin(),
                                     image.bytes.begin() + length);
    expect_error(truncated, ErrorCode::truncated_header, length, 0);
  }

  std::vector<std::byte> no_table(image.bytes.begin(),
                                  image.bytes.begin() + 128);
  expect_error(no_table, ErrorCode::truncated_image, 128,
               fwimg::header::kTotalSize);

  const std::size_t half = image.bytes.size() / 2;
  std::vector<std::byte> half_image(image.bytes.begin(),
                                    image.bytes.begin() + half);
  expect_error(half_image, ErrorCode::truncated_image, half,
               fwimg::header::kTotalSize);

  std::vector<std::byte> dirty = image.bytes;
  dirty.insert(dirty.end(), {std::byte{0xDE}, std::byte{0xAD}});
  expect_error(dirty, ErrorCode::trailing_data, image.total_size,
               fwimg::header::kTotalSize);
}

void test_header_errors() {
  {
    std::vector<std::byte> bytes = default_image().bytes;
    bytes[3] ^= std::byte{0x80};
    expect_error(bytes, ErrorCode::bad_magic, 3, fwimg::header::kMagic);
  }
  {
    std::vector<std::byte> bytes = default_image().bytes;
    testfw::write_u16(bytes, fwimg::header::kFormatVersion, 2);
    testfw::fix_header_crc(bytes);
    expect_error(bytes, ErrorCode::unsupported_version,
                 fwimg::header::kFormatVersion,
                 fwimg::header::kFormatVersion);
  }
  {
    std::vector<std::byte> bytes = default_image().bytes;
    testfw::write_u16(bytes, fwimg::header::kHeaderSize, 120);
    testfw::fix_header_crc(bytes);
    expect_error(bytes, ErrorCode::unsupported_header_size,
                 fwimg::header::kHeaderSize, fwimg::header::kHeaderSize);
  }
  {
    std::vector<std::byte> bytes = default_image().bytes;
    bytes[0x55] ^= std::byte{0x01};
    expect_error(bytes, ErrorCode::header_checksum_mismatch,
                 fwimg::header::kHeaderCrc32c,
                 fwimg::header::kHeaderCrc32c);
  }
  {
    std::vector<std::byte> bytes = default_image().bytes;
    bytes[fwimg::header::kReserved3 + 3] = std::byte{0x7F};
    testfw::fix_header_crc(bytes);
    expect_error(bytes, ErrorCode::reserved_field_nonzero,
                 fwimg::header::kReserved3 + 3, fwimg::header::kReserved3 + 3);
  }
  {
    std::vector<std::byte> bytes = default_image().bytes;
    testfw::write_u32(bytes, fwimg::header::kFlags,
                      fwimg::kFlagRollbackAllowed | 0x80000000u);
    testfw::fix_header_crc(bytes);
    expect_error(bytes, ErrorCode::invalid_flags,
                 fwimg::header::kFlags + 3, fwimg::header::kFlags);
  }
  {
    std::vector<std::byte> bytes = default_image().bytes;
    testfw::write_u32(
        bytes, fwimg::header::kFlags,
        fwimg::kFlagRollbackAllowed | fwimg::kFlagRollbackForbidden);
    testfw::fix_header_crc(bytes);
    expect_error(bytes, ErrorCode::conflicting_flags, fwimg::header::kFlags,
                 fwimg::header::kFlags);
  }
  {
    std::vector<std::byte> bytes = default_image().bytes;
    testfw::write_u32(bytes, fwimg::header::kFlags,
                      fwimg::kFlagSigned | fwimg::kFlagUnsigned);
    testfw::fix_header_crc(bytes);
    expect_error(bytes, ErrorCode::conflicting_flags, fwimg::header::kFlags,
                 fwimg::header::kFlags);
  }
  {
    testfw::ImageSpec spec;
    spec.parts = {testfw::PartSpec{1, 0, 8, 0, 1}};
    spec.signature_size = 0;
    testfw::BuiltImage image = testfw::build_image(spec);
    expect_error(image.bytes, ErrorCode::invalid_flags,
                 fwimg::header::kSignatureSize,
                 fwimg::header::kSignatureSize);
  }
  {
    testfw::ImageSpec spec;
    spec.flags = fwimg::kFlagRollbackAllowed;
    spec.global_hash_size = 0;
    spec.signature_size = 0;
    spec.parts = {testfw::PartSpec{1, 0, 8, 0, 1}};
    std::vector<std::byte> bytes = testfw::build_image(spec).bytes;
    testfw::write_u64(bytes, fwimg::header::kSignatureSize, 8);
    testfw::fix_header_crc(bytes);
    expect_error(bytes, ErrorCode::invalid_flags,
                 fwimg::header::kSignatureSize,
                 fwimg::header::kSignatureSize);
  }
  {
    std::vector<std::byte> bytes = default_image().bytes;
    testfw::write_u32(bytes, fwimg::header::kFlags,
                      fwimg::kFlagRollbackForbidden | fwimg::kFlagSigned);
    testfw::write_u64(bytes, fwimg::header::kGeneration, 2);
    testfw::fix_header_crc(bytes);
    expect_error(bytes, ErrorCode::rollback_detected,
                 fwimg::header::kGeneration, fwimg::header::kGeneration);
  }
  {
    testfw::ImageSpec spec;
    spec.flags = fwimg::kFlagRollbackAllowed | fwimg::kFlagSigned;
    spec.generation = 1;
    spec.minimum_version = 9;
    spec.parts = {testfw::PartSpec{1, 0, 8, 0, 1}};
    const testfw::BuiltImage image = testfw::build_image(spec);
    const Result result = fwimg::parse(image.bytes);
    CHECK(result.ok());
    CHECK(result.image.generation == 1);
    CHECK(result.image.minimum_version == 9);
  }
  {
    std::vector<std::byte> bytes = default_image().bytes;
    testfw::write_u64(bytes, fwimg::header::kTotalSize, 64);
    testfw::fix_header_crc(bytes);
    expect_error(bytes, ErrorCode::invalid_image_size, 64,
                 fwimg::header::kTotalSize);
  }
}

void test_table_errors() {
  {
    std::vector<std::byte> bytes = default_image().bytes;
    testfw::write_u64(bytes, fwimg::header::kPartitionTableOffset, 64);
    testfw::fix_header_crc(bytes);
    expect_error(bytes, ErrorCode::invalid_partition_table,
                 fwimg::header::kPartitionTableOffset,
                 fwimg::header::kPartitionTableOffset);
  }
  {
    std::vector<std::byte> bytes = default_image().bytes;
    testfw::write_u64(bytes, fwimg::header::kPartitionTableSize, 55);
    testfw::fix_header_crc(bytes);
    expect_error(bytes, ErrorCode::invalid_partition_table,
                 fwimg::header::kPartitionTableSize,
                 fwimg::header::kPartitionTableSize);
  }
  {
    std::vector<std::byte> bytes = default_image().bytes;
    testfw::write_u64(bytes, fwimg::header::kPartitionTableOffset,
                      bytes.size() - 4);
    testfw::fix_header_crc(bytes);
    expect_error(bytes, ErrorCode::invalid_partition_table, bytes.size(),
                 fwimg::header::kPartitionTableOffset);
  }
  {
    std::vector<std::byte> bytes = default_image().bytes;
    testfw::write_u32(bytes, fwimg::header::kPartitionCount,
                      fwimg::kMaxPartitions + 1u);
    testfw::fix_header_crc(bytes);
    expect_error(bytes, ErrorCode::too_many_partitions,
                 fwimg::header::kPartitionCount,
                 fwimg::header::kPartitionCount);
  }
  {
    std::vector<std::byte> bytes = default_image().bytes;
    testfw::write_u32(bytes, fwimg::header::kPartitionEntrySize, 64);
    testfw::fix_header_crc(bytes);
    expect_error(bytes, ErrorCode::invalid_partition_table,
                 fwimg::header::kPartitionEntrySize,
                 fwimg::header::kPartitionEntrySize);
  }
}

void test_partition_errors() {
  const testfw::BuiltImage image = default_image();
  const std::uint64_t entry0 = image.table_offset;
  const std::uint64_t entry1 = entry0 + fwimg::kPartitionEntrySize;

  {
    std::vector<std::byte> bytes = image.bytes;
    testfw::write_u64(bytes, entry1 + fwimg::partition::kOffset,
                      image.parts[0].data_offset);
    expect_error(bytes, ErrorCode::partition_overlap,
                 image.parts[0].data_offset,
                 entry1 + fwimg::partition::kOffset, 1);
  }
  {
    std::vector<std::byte> bytes = image.bytes;
    testfw::write_u64(bytes, entry1 + fwimg::partition::kOffset,
                      image.parts[0].data_offset + 16);
    expect_error(bytes, ErrorCode::partition_overlap,
                 image.parts[0].data_offset + 16,
                 entry1 + fwimg::partition::kOffset, 1);
  }
  {
    std::vector<std::byte> bytes = image.bytes;
    testfw::write_u64(bytes, entry1 + fwimg::partition::kSize,
                      image.total_size * 4);
    expect_error(bytes, ErrorCode::partition_out_of_bounds, image.total_size,
                 entry1 + fwimg::partition::kSize, 1);
  }
  {
    std::vector<std::byte> bytes = image.bytes;
    testfw::write_u64(bytes, entry1 + fwimg::partition::kOffset,
                      image.total_size + 1);
    testfw::write_u64(bytes, entry1 + fwimg::partition::kSize, 0);
    expect_error(bytes, ErrorCode::partition_out_of_bounds, image.total_size,
                 entry1 + fwimg::partition::kOffset, 1);
  }
  {
    std::vector<std::byte> bytes = image.bytes;
    testfw::write_u64(bytes, entry1 + fwimg::partition::kHashOffset,
                      image.total_size - 4);
    testfw::write_u64(bytes, entry1 + fwimg::partition::kHashSize, 32);
    expect_error(bytes, ErrorCode::hash_region_out_of_bounds, image.total_size,
                 entry1 + fwimg::partition::kHashSize, 1);
  }
  {
    std::vector<std::byte> bytes = image.bytes;
    testfw::write_u64(bytes, entry1 + fwimg::partition::kHashOffset,
                      image.total_size + 1);
    testfw::write_u64(bytes, entry1 + fwimg::partition::kHashSize, 0);
    expect_error(bytes, ErrorCode::hash_region_out_of_bounds, image.total_size,
                 entry1 + fwimg::partition::kHashOffset, 1);
  }
  {
    std::vector<std::byte> bytes = image.bytes;
    testfw::write_u64(bytes, entry1 + fwimg::partition::kHashOffset,
                      image.parts[0].data_offset);
    expect_error(bytes, ErrorCode::partition_overlap,
                 image.parts[0].data_offset,
                 entry1 + fwimg::partition::kHashOffset, 1);
  }
  {
    std::vector<std::byte> bytes = image.bytes;
    testfw::write_u32(bytes, entry1 + fwimg::partition::kId,
                      image.parts[0].id);
    expect_error(bytes, ErrorCode::duplicate_partition_id,
                 entry1 + fwimg::partition::kId,
                 entry1 + fwimg::partition::kId, 1);
  }
  {
    std::vector<std::byte> bytes = image.bytes;
    testfw::write_u32(bytes, entry1 + fwimg::partition::kFlags,
                      fwimg::kPartitionFlagRollbackAllowed |
                          fwimg::kPartitionFlagRollbackForbidden);
    expect_error(bytes, ErrorCode::conflicting_flags,
                 entry1 + fwimg::partition::kFlags,
                 entry1 + fwimg::partition::kFlags, 1);
  }
  {
    std::vector<std::byte> bytes = image.bytes;
    testfw::write_u32(bytes, entry1 + fwimg::partition::kFlags,
                      fwimg::kPartitionFlagSigned |
                          fwimg::kPartitionFlagUnsigned);
    expect_error(bytes, ErrorCode::conflicting_flags,
                 entry1 + fwimg::partition::kFlags,
                 entry1 + fwimg::partition::kFlags, 1);
  }
  {
    std::vector<std::byte> bytes = image.bytes;
    testfw::write_u32(bytes, entry1 + fwimg::partition::kFlags,
                      0x80000000u);
    expect_error(bytes, ErrorCode::invalid_flags,
                 entry1 + fwimg::partition::kFlags + 3,
                 entry1 + fwimg::partition::kFlags, 1);
  }
  {
    std::vector<std::byte> bytes = image.bytes;
    bytes[entry1 + fwimg::partition::kReserved1 + 5] = std::byte{1};
    expect_error(bytes, ErrorCode::reserved_field_nonzero,
                 entry1 + fwimg::partition::kReserved1 + 5,
                 entry1 + fwimg::partition::kReserved1 + 5, 1);
  }
}

void test_region_errors() {
  const testfw::BuiltImage image = default_image();
  {
    std::vector<std::byte> bytes = image.bytes;
    testfw::write_u64(bytes, fwimg::header::kHashRegionOffset,
                      image.total_size - 3);
    testfw::fix_header_crc(bytes);
    expect_error(bytes, ErrorCode::hash_region_out_of_bounds, image.total_size,
                 fwimg::header::kHashRegionOffset);
  }
  {
    std::vector<std::byte> bytes = image.bytes;
    testfw::write_u64(bytes, fwimg::header::kSignatureOffset,
                      image.total_size - 1);
    testfw::fix_header_crc(bytes);
    expect_error(bytes, ErrorCode::signature_out_of_bounds, image.total_size,
                 fwimg::header::kSignatureOffset);
  }
  {
    std::vector<std::byte> bytes = image.bytes;
    testfw::write_u64(bytes, fwimg::header::kHashRegionOffset, 0);
    testfw::write_u64(bytes, fwimg::header::kHashRegionSize, 16);
    testfw::fix_header_crc(bytes);
    expect_error(bytes, ErrorCode::partition_overlap, 0,
                 fwimg::header::kHashRegionOffset);
  }
  {
    std::vector<std::byte> bytes = image.bytes;
    testfw::write_u64(bytes, fwimg::header::kSignatureOffset,
                      image.total_size - 64);
    testfw::write_u64(bytes, fwimg::header::kSignatureSize, 128);
    testfw::fix_header_crc(bytes);
    expect_error(bytes, ErrorCode::signature_out_of_bounds, image.total_size,
                 fwimg::header::kSignatureOffset);
  }
}

void test_empty_and_gap_formats() {
  {
    testfw::ImageSpec spec;
    spec.global_hash_size = 0;
    spec.signature_size = 0;
    spec.flags = fwimg::kFlagRollbackAllowed;
    spec.parts.clear();
    const testfw::BuiltImage image = testfw::build_image(spec);
    const Result result = fwimg::parse(image.bytes);
    CHECK(result.ok());
    CHECK(result.image.partitions.empty());
    CHECK_OFFSET(result.image.total_size, 128);
    check_chunk_equivalence(image.bytes);
  }
  {
    // A table placed after a declared gap is accepted only when every byte is
    // still inside total_size.  Relocate the table and leave a zero gap.
    const testfw::BuiltImage base = default_image();
    const std::uint64_t old_table = base.table_offset;
    constexpr std::uint64_t kGap = 96;
    const std::uint64_t new_table = old_table + kGap;
    std::vector<std::byte> bytes;
    bytes.reserve(base.bytes.size() + kGap);
    bytes.insert(bytes.end(), base.bytes.begin(), base.bytes.begin() + 128);
    bytes.insert(bytes.end(), kGap, std::byte{0});
    bytes.insert(bytes.end(), base.bytes.begin() + 128, base.bytes.end());
    const std::uint64_t shift = kGap;
    auto& image = bytes;
    testfw::write_u64(image, fwimg::header::kPartitionTableOffset, new_table);
    for (std::size_t i = 0; i < base.parts.size(); ++i) {
      const std::uint64_t entry =
          new_table + i * fwimg::kPartitionEntrySize;
      testfw::write_u64(
          image, entry + fwimg::partition::kOffset,
          fwimg::detail::load_u64(image.data() + entry +
                                  fwimg::partition::kOffset) +
              shift);
      testfw::write_u64(image, entry + fwimg::partition::kHashOffset,
                        fwimg::detail::load_u64(
                            image.data() + entry +
                            fwimg::partition::kHashOffset) +
                            shift);
    }
    testfw::write_u64(image, fwimg::header::kHashRegionOffset,
                      base.global_hash_offset + shift);
    testfw::write_u64(image, fwimg::header::kSignatureOffset,
                      base.signature_offset + shift);
    testfw::write_u64(image, fwimg::header::kTotalSize, bytes.size());
    testfw::fix_header_crc(bytes);
    const Result result = fwimg::parse(bytes);
    CHECK(result.ok());
    check_chunk_equivalence(bytes);
  }
}

void test_many_partitions() {
  testfw::ImageSpec spec;
  spec.global_hash_size = 0;
  spec.signature_size = 0;
  spec.flags = fwimg::kFlagRollbackAllowed;
  spec.parts.reserve(fwimg::kMaxPartitions);
  for (std::uint32_t i = 0; i < fwimg::kMaxPartitions; ++i) {
    spec.parts.push_back(testfw::PartSpec{i + 1, 0, 1, 1, 1});
  }
  const testfw::BuiltImage image = testfw::build_image(spec);
  fwimg::Parser parser;
  const FeedStatus status = parser.feed(image.bytes);
  CHECK(status == FeedStatus::complete);
  CHECK(parser.result().ok());
  CHECK(parser.result().image.partitions.size() == fwimg::kMaxPartitions);
  CHECK(parser.memory_footprint() < 2u * 1024u * 1024u);
  std::printf("max-partition parser footprint: %zu bytes\n",
              parser.memory_footprint());
}

void test_reset_and_pointer_overloads() {
  const testfw::BuiltImage image = default_image();
  fwimg::Parser parser;
  const std::size_t half = image.bytes.size() / 2;
  CHECK(parser.feed(image.bytes.data(), half) == FeedStatus::need_more_data);
  parser.reset();
  CHECK(parser.feed(static_cast<const void*>(image.bytes.data()),
                    image.bytes.size()) == FeedStatus::complete);
  CHECK(parser.finish().ok());
  CHECK(parser.memory_footprint() < 2u * 1024u * 1024u);

  const Result result =
      fwimg::parse(static_cast<const void*>(image.bytes.data()),
                   image.bytes.size());
  CHECK(result.ok());
}

void test_mutation_equivalence() {
  const testfw::BuiltImage image = default_image();
  std::mt19937 rng(0xC0FFEEu);
  for (int iteration = 0; iteration < 300; ++iteration) {
    std::vector<std::byte> bytes = image.bytes;
    const std::size_t index = rng() % bytes.size();
    bytes[index] ^= static_cast<std::byte>(1u << (rng() % 8u));
    if (rng() % 3u != 0 && index < 128) {
      testfw::fix_header_crc(bytes);
    }
    check_chunk_equivalence(bytes);
  }
  for (int iteration = 0; iteration < 300; ++iteration) {
    const std::size_t length = rng() % 700u;
    std::vector<std::byte> bytes(length);
    for (std::byte& value : bytes) {
      value = static_cast<std::byte>(rng() & 0xFFu);
    }
    check_chunk_equivalence(bytes);
  }
}

}  // namespace

int main() {
  test_valid_image();
  test_truncation_and_trailing();
  test_header_errors();
  test_table_errors();
  test_partition_errors();
  test_region_errors();
  test_empty_and_gap_formats();
  test_many_partitions();
  test_reset_and_pointer_overloads();
  test_mutation_equivalence();

  if (g_failures != 0) {
    std::fprintf(stderr, "%d test checks failed\n", g_failures);
    return 1;
  }
  std::puts("all fwimg tests passed");
  return 0;
}
