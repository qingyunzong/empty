#include "fwimg/parser.hpp"

#include <algorithm>
#include <bit>
#include <cstring>
#include <utility>
#include <vector>

namespace fwimg {
namespace {

constexpr std::uint64_t kNoField = 0;

struct Range {
  std::uint64_t begin = 0;
  std::uint64_t end = 0;
  std::uint64_t field_offset = 0;
  std::uint32_t partition_index = kNoPartition;
  std::uint8_t kind = 0;
};

bool first_nonzero(const std::byte* data, std::size_t size,
                   std::uint64_t base, std::uint64_t& absolute) noexcept {
  for (std::size_t i = 0; i < size; ++i) {
    if (data[i] != std::byte{0}) {
      absolute = base + i;
      return true;
    }
  }
  return false;
}

bool region_in_bounds(std::uint64_t offset, std::uint64_t size,
                      std::uint64_t total) noexcept {
  if (offset > total) {
    return false;
  }
  return size <= total - offset;
}

std::uint64_t first_byte_outside(std::uint64_t offset, std::uint64_t size,
                                 std::uint64_t total) noexcept {
  (void)offset;
  (void)size;
  return total;
}

bool range_less(const Range& lhs, const Range& rhs) noexcept {
  if (lhs.begin != rhs.begin) {
    return lhs.begin < rhs.begin;
  }
  if (lhs.kind != rhs.kind) {
    return lhs.kind < rhs.kind;
  }
  return lhs.partition_index < rhs.partition_index;
}

}  // namespace

Parser::Parser(std::size_t max_partitions)
    : max_partitions_(
          std::min<std::size_t>(max_partitions, kMaxPartitions)) {}

Parser::Parser(Parser&& other) noexcept { *this = std::move(other); }

Parser& Parser::operator=(Parser&& other) noexcept {
  if (this == &other) {
    return *this;
  }
  header_ = other.header_;
  table_ = std::move(other.table_);
  table_read_ = other.table_read_;
  max_partitions_ = other.max_partitions_;
  position_ = other.position_;
  gap_target_ = other.gap_target_;
  state_ = other.state_;
  result_ = std::move(other.result_);

  other.header_.fill(std::byte{0});
  other.table_.clear();
  other.table_read_ = 0;
  other.position_ = 0;
  other.gap_target_ = 0;
  other.state_ = State::header;
  other.result_ = Result{};
  return *this;
}

FeedStatus Parser::status() const noexcept {
  switch (state_) {
    case State::complete:
      return FeedStatus::complete;
    case State::failed:
      return FeedStatus::error;
    default:
      return FeedStatus::need_more_data;
  }
}

FeedStatus Parser::fail(ErrorCode code, std::uint64_t offset,
                        std::uint64_t field_offset,
                        std::uint32_t partition_index) noexcept {
  state_ = State::failed;
  result_.complete = false;
  result_.error.code = code;
  result_.error.offset = offset;
  result_.error.field_offset = field_offset;
  result_.error.partition_index = partition_index;
  return FeedStatus::error;
}

void Parser::parse_header() {
  const std::byte* const h = header_.data();

  for (std::size_t i = 0; i < kMagic.size(); ++i) {
    if (h[i] != kMagic[i]) {
      fail(ErrorCode::bad_magic, i, header::kMagic);
      return;
    }
  }

  const std::uint16_t version = detail::load_u16(h + header::kFormatVersion);
  if (version != kFormatVersion) {
    fail(ErrorCode::unsupported_version, header::kFormatVersion,
         header::kFormatVersion);
    return;
  }

  const std::uint16_t header_size = detail::load_u16(h + header::kHeaderSize);
  if (header_size != kHeaderSize) {
    fail(ErrorCode::unsupported_header_size, header::kHeaderSize,
         header::kHeaderSize);
    return;
  }

  std::array<std::byte, kHeaderSize> crc_header = header_;
  detail::store_u32(crc_header.data() + header::kHeaderCrc32c, 0);
  const std::uint32_t stored_crc =
      detail::load_u32(h + header::kHeaderCrc32c);
  const std::uint32_t computed_crc = crc32c(crc_header);
  if (stored_crc != computed_crc) {
    fail(ErrorCode::header_checksum_mismatch, header::kHeaderCrc32c,
         header::kHeaderCrc32c);
    return;
  }

  std::uint64_t nonzero_offset = 0;
  if (first_nonzero(h + header::kReserved0, 4, header::kReserved0,
                    nonzero_offset) ||
      first_nonzero(h + header::kReserved1, 4, header::kReserved1,
                    nonzero_offset) ||
      first_nonzero(h + header::kReserved2, 4, header::kReserved2,
                    nonzero_offset) ||
      first_nonzero(h + header::kReserved3, header::kReserved3Size,
                    header::kReserved3, nonzero_offset)) {
    fail(ErrorCode::reserved_field_nonzero, nonzero_offset, nonzero_offset);
    return;
  }

  const std::uint64_t total_size = detail::load_u64(h + header::kTotalSize);
  if (total_size < kHeaderSize) {
    fail(ErrorCode::invalid_image_size, total_size, header::kTotalSize);
    return;
  }

  const std::uint32_t flags = detail::load_u32(h + header::kFlags);
  const std::uint32_t unknown_flags = flags & ~kKnownGlobalFlags;
  if (unknown_flags != 0) {
    const unsigned bit = std::countr_zero(unknown_flags);
    const std::uint64_t bad_offset = header::kFlags + bit / 8;
    fail(ErrorCode::invalid_flags, bad_offset, header::kFlags);
    return;
  }
  if ((flags & (kFlagRollbackAllowed | kFlagRollbackForbidden)) ==
          (kFlagRollbackAllowed | kFlagRollbackForbidden) ||
      (flags & (kFlagSigned | kFlagUnsigned)) ==
          (kFlagSigned | kFlagUnsigned)) {
    fail(ErrorCode::conflicting_flags, header::kFlags, header::kFlags);
    return;
  }

  const std::uint64_t hash_offset =
      detail::load_u64(h + header::kHashRegionOffset);
  const std::uint64_t hash_size =
      detail::load_u64(h + header::kHashRegionSize);
  if (!region_in_bounds(hash_offset, hash_size, total_size)) {
    fail(ErrorCode::hash_region_out_of_bounds,
         first_byte_outside(hash_offset, hash_size, total_size),
         header::kHashRegionOffset);
    return;
  }

  const std::uint64_t signature_offset =
      detail::load_u64(h + header::kSignatureOffset);
  const std::uint64_t signature_size =
      detail::load_u64(h + header::kSignatureSize);
  if (!region_in_bounds(signature_offset, signature_size, total_size)) {
    fail(ErrorCode::signature_out_of_bounds,
         first_byte_outside(signature_offset, signature_size, total_size),
         header::kSignatureOffset);
    return;
  }

  if ((flags & kFlagSigned) != 0 && signature_size == 0) {
    fail(ErrorCode::invalid_flags, header::kSignatureSize,
         header::kSignatureSize);
    return;
  }
  if ((flags & kFlagSigned) == 0 && signature_size != 0) {
    fail(ErrorCode::invalid_flags, header::kSignatureSize,
         header::kSignatureSize);
    return;
  }

  const std::uint64_t generation =
      detail::load_u64(h + header::kGeneration);
  const std::uint64_t minimum_version =
      detail::load_u64(h + header::kMinimumVersion);
  if (generation < minimum_version && (flags & kFlagRollbackAllowed) == 0) {
    fail(ErrorCode::rollback_detected, header::kGeneration,
         header::kGeneration);
    return;
  }

  const std::uint32_t partition_count =
      detail::load_u32(h + header::kPartitionCount);
  if (partition_count > max_partitions_) {
    fail(ErrorCode::too_many_partitions, header::kPartitionCount,
         header::kPartitionCount);
    return;
  }

  const std::uint32_t entry_size =
      detail::load_u32(h + header::kPartitionEntrySize);
  if (entry_size != kPartitionEntrySize) {
    fail(ErrorCode::invalid_partition_table, header::kPartitionEntrySize,
         header::kPartitionEntrySize);
    return;
  }

  const std::uint64_t expected_table_size =
      static_cast<std::uint64_t>(partition_count) * entry_size;
  const std::uint64_t table_offset =
      detail::load_u64(h + header::kPartitionTableOffset);
  const std::uint64_t table_size =
      detail::load_u64(h + header::kPartitionTableSize);
  if (table_offset < kHeaderSize || table_size != expected_table_size ||
      !region_in_bounds(table_offset, table_size, total_size)) {
    const std::uint64_t field_offset =
        table_size != expected_table_size ? header::kPartitionTableSize
                                          : header::kPartitionTableOffset;
    const std::uint64_t bad_offset =
        !region_in_bounds(table_offset, table_size, total_size)
            ? first_byte_outside(table_offset, table_size, total_size)
            : field_offset;
    fail(ErrorCode::invalid_partition_table, bad_offset, field_offset);
    return;
  }

  result_.image.format_version = version;
  result_.image.flags = flags;
  result_.image.total_size = total_size;
  result_.image.partition_table_offset = table_offset;
  result_.image.partition_table_size = table_size;
  result_.image.hash_region_offset = hash_offset;
  result_.image.hash_region_size = hash_size;
  result_.image.generation = generation;
  result_.image.minimum_version = minimum_version;
  result_.image.signature_offset = signature_offset;
  result_.image.signature_size = signature_size;
  result_.image.header_crc32c = stored_crc;

  if (table_size == 0) {
    parse_table();
    return;
  }

  table_.resize(static_cast<std::size_t>(table_size));
  table_read_ = 0;
  if (table_offset > position_) {
    state_ = State::gap;
    gap_target_ = table_offset;
  } else {
    state_ = State::table;
  }
}

void Parser::parse_table() {
  const std::uint32_t partition_count =
      detail::load_u32(header_.data() + header::kPartitionCount);
  const std::uint64_t table_offset =
      detail::load_u64(header_.data() + header::kPartitionTableOffset);
  const std::uint64_t total_size =
      detail::load_u64(header_.data() + header::kTotalSize);

  auto& partitions = result_.image.partitions;
  partitions.clear();
  partitions.reserve(partition_count);

  std::vector<Range> ranges;
  ranges.reserve(static_cast<std::size_t>(partition_count) * 2u + 4u);

  ranges.push_back(Range{0, kHeaderSize, header::kHeaderSize, kNoPartition,
                         static_cast<std::uint8_t>(0)});
  if (result_.image.partition_table_size != 0) {
    ranges.push_back(Range{result_.image.partition_table_offset,
                           result_.image.partition_table_offset +
                               result_.image.partition_table_size,
                           header::kPartitionTableOffset, kNoPartition,
                           static_cast<std::uint8_t>(1)});
  }
  if (result_.image.hash_region_size != 0) {
    ranges.push_back(Range{result_.image.hash_region_offset,
                           result_.image.hash_region_offset +
                               result_.image.hash_region_size,
                           header::kHashRegionOffset, kNoPartition,
                           static_cast<std::uint8_t>(2)});
  }
  if (result_.image.signature_size != 0) {
    ranges.push_back(Range{result_.image.signature_offset,
                           result_.image.signature_offset +
                               result_.image.signature_size,
                           header::kSignatureOffset, kNoPartition,
                           static_cast<std::uint8_t>(3)});
  }

  struct IdEntry {
    std::uint32_t id;
    std::uint32_t index;
  };
  std::vector<IdEntry> ids;
  ids.reserve(partition_count);

  for (std::uint32_t index = 0; index < partition_count; ++index) {
    const std::uint64_t base =
        table_offset + static_cast<std::uint64_t>(index) * kPartitionEntrySize;
    const std::byte* const entry =
        table_.data() + static_cast<std::size_t>(index) * kPartitionEntrySize;

    std::uint64_t nonzero_offset = 0;
    if (first_nonzero(entry + partition::kReserved0, 4,
                      base + partition::kReserved0, nonzero_offset) ||
        first_nonzero(entry + partition::kReserved1, partition::kReserved1Size,
                      base + partition::kReserved1, nonzero_offset)) {
      fail(ErrorCode::reserved_field_nonzero, nonzero_offset, nonzero_offset,
           index);
      return;
    }

    const std::uint32_t flags = detail::load_u32(entry + partition::kFlags);
    const std::uint32_t unknown_flags = flags & ~kKnownPartitionFlags;
    if (unknown_flags != 0) {
      const unsigned bit = std::countr_zero(unknown_flags);
      const std::uint64_t bad_offset = base + partition::kFlags + bit / 8;
      fail(ErrorCode::invalid_flags, bad_offset, base + partition::kFlags,
           index);
      return;
    }
    if ((flags &
         (kPartitionFlagRollbackAllowed | kPartitionFlagRollbackForbidden)) ==
            (kPartitionFlagRollbackAllowed |
             kPartitionFlagRollbackForbidden) ||
        (flags & (kPartitionFlagSigned | kPartitionFlagUnsigned)) ==
            (kPartitionFlagSigned | kPartitionFlagUnsigned)) {
      fail(ErrorCode::conflicting_flags, base + partition::kFlags,
           base + partition::kFlags, index);
      return;
    }

    const std::uint32_t id = detail::load_u32(entry + partition::kId);
    const std::uint64_t offset =
        detail::load_u64(entry + partition::kOffset);
    const std::uint64_t size = detail::load_u64(entry + partition::kSize);
    const std::uint64_t hash_offset =
        detail::load_u64(entry + partition::kHashOffset);
    const std::uint64_t hash_size =
        detail::load_u64(entry + partition::kHashSize);
    const std::uint32_t part_version =
        detail::load_u32(entry + partition::kVersion);

    if (!region_in_bounds(offset, size, total_size)) {
      fail(ErrorCode::partition_out_of_bounds,
           first_byte_outside(offset, size, total_size),
           base + (offset > total_size ? partition::kOffset
                                       : partition::kSize),
           index);
      return;
    }
    if (!region_in_bounds(hash_offset, hash_size, total_size)) {
      fail(ErrorCode::hash_region_out_of_bounds,
           first_byte_outside(hash_offset, hash_size, total_size),
           base + (hash_offset > total_size ? partition::kHashOffset
                                            : partition::kHashSize),
           index);
      return;
    }

    partitions.push_back(PartitionInfo{id, flags, offset, size, hash_offset,
                                       hash_size, part_version});
    ids.push_back(IdEntry{id, index});

    if (size != 0) {
      ranges.push_back(
          Range{offset, offset + size, base + partition::kOffset, index,
                static_cast<std::uint8_t>(4)});
    }
    if (hash_size != 0) {
      ranges.push_back(
          Range{hash_offset, hash_offset + hash_size,
                base + partition::kHashOffset, index,
                static_cast<std::uint8_t>(5)});
    }
  }

  std::sort(ids.begin(), ids.end(), [](const IdEntry& lhs,
                                      const IdEntry& rhs) {
    if (lhs.id != rhs.id) {
      return lhs.id < rhs.id;
    }
    return lhs.index < rhs.index;
  });
  for (std::size_t i = 1; i < ids.size(); ++i) {
    if (ids[i - 1].id == ids[i].id) {
      const std::uint64_t base =
          table_offset +
          static_cast<std::uint64_t>(ids[i].index) * kPartitionEntrySize;
      fail(ErrorCode::duplicate_partition_id, base + partition::kId,
           base + partition::kId, ids[i].index);
      return;
    }
  }

  std::sort(ranges.begin(), ranges.end(), range_less);
  std::uint64_t covered_until = 0;
  for (const Range& range : ranges) {
    if (range.begin < covered_until) {
      fail(ErrorCode::partition_overlap, range.begin, range.field_offset,
           range.partition_index);
      return;
    }
    covered_until = std::max(covered_until, range.end);
  }

  state_ = State::body;
  if (position_ == total_size) {
    state_ = State::complete;
    result_.complete = true;
  }
}

FeedStatus Parser::feed(std::span<const std::byte> bytes) {
  if (state_ == State::failed) {
    return FeedStatus::error;
  }

  std::size_t consumed = 0;
  while (consumed < bytes.size()) {
    switch (state_) {
      case State::failed:
        return FeedStatus::error;

      case State::complete:
        fail(ErrorCode::trailing_data,
             detail::load_u64(header_.data() + header::kTotalSize),
             header::kTotalSize);
        return FeedStatus::error;

      case State::header: {
        const std::size_t available = bytes.size() - consumed;
        const std::size_t needed =
            static_cast<std::size_t>(kHeaderSize - position_);
        const std::size_t take = std::min(available, needed);
        std::memcpy(header_.data() + static_cast<std::size_t>(position_),
                    bytes.data() + consumed, take);
        position_ += take;
        consumed += take;
        if (position_ == kHeaderSize) {
          parse_header();
          if (state_ == State::failed) {
            return FeedStatus::error;
          }
        }
        break;
      }

      case State::gap: {
        const std::size_t available = bytes.size() - consumed;
        const std::uint64_t remaining = gap_target_ - position_;
        const std::size_t take = static_cast<std::size_t>(
            std::min<std::uint64_t>(available, remaining));
        position_ += take;
        consumed += take;
        if (position_ == gap_target_) {
          state_ = State::table;
        }
        break;
      }

      case State::table: {
        const std::size_t available = bytes.size() - consumed;
        const std::size_t remaining = table_.size() - table_read_;
        const std::size_t take = std::min(available, remaining);
        std::memcpy(table_.data() + table_read_, bytes.data() + consumed,
                    take);
        table_read_ += take;
        position_ += take;
        consumed += take;
        if (table_read_ == table_.size()) {
          parse_table();
          if (state_ == State::failed) {
            return FeedStatus::error;
          }
        }
        break;
      }

      case State::body: {
        const std::uint64_t total_size =
            detail::load_u64(header_.data() + header::kTotalSize);
        const std::uint64_t remaining_in_image = total_size - position_;
        const std::size_t available = bytes.size() - consumed;
        if (available > remaining_in_image) {
          position_ += remaining_in_image;
          fail(ErrorCode::trailing_data, total_size, header::kTotalSize);
          return FeedStatus::error;
        }
        position_ += available;
        consumed += available;
        if (position_ == total_size) {
          state_ = State::complete;
          result_.complete = true;
        }
        break;
      }
    }
  }

  return status();
}

const Result& Parser::finish() noexcept {
  if (state_ == State::failed || state_ == State::complete) {
    return result_;
  }

  if (state_ == State::header) {
    fail(ErrorCode::truncated_header, position_, kNoField);
    return result_;
  }

  const std::uint64_t total_size =
      detail::load_u64(header_.data() + header::kTotalSize);
  if (position_ == total_size) {
    state_ = State::complete;
    result_.complete = true;
    return result_;
  }
  fail(ErrorCode::truncated_image, position_, header::kTotalSize);
  return result_;
}

std::size_t Parser::memory_footprint() const noexcept {
  return sizeof(*this) + table_.capacity() * sizeof(std::byte) +
         result_.image.partitions.capacity() * sizeof(PartitionInfo);
}

void Parser::reset() {
  header_.fill(std::byte{0});
  table_.clear();
  table_.shrink_to_fit();
  table_read_ = 0;
  position_ = 0;
  gap_target_ = 0;
  state_ = State::header;
  result_ = Result{};
}

Result parse(std::span<const std::byte> bytes, std::size_t max_partitions) {
  Parser parser(max_partitions);
  const FeedStatus status = parser.feed(bytes);
  if (status != FeedStatus::error) {
    parser.finish();
  }
  return parser.result();
}

}  // namespace fwimg
