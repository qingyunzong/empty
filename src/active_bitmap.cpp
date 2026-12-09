#include "lve/active_bitmap.hpp"

#include <cstring>

#include "lve/codec.hpp"
#include "lve/crc32.hpp"
#include "lve/types.hpp"

namespace lve {

ActiveBitmap::ActiveBitmap(std::uint64_t maximum_record_id) {
  reserve_ids(maximum_record_id);
}

void ActiveBitmap::reserve_ids(std::uint64_t maximum_record_id) {
  if (maximum_record_id <= capacity_ids_) {
    return;
  }
  capacity_ids_ = maximum_record_id;
  const std::size_t required_words =
      static_cast<std::size_t>((maximum_record_id + 63U) / 64U);
  words_.resize(required_words, 0);
}

void ActiveBitmap::set(std::uint64_t record_id, bool active) {
  if (record_id == 0) {
    throw LveError("record id must be nonzero");
  }
  reserve_ids(record_id);
  const std::uint64_t index = record_id - 1;
  const std::size_t word_index = static_cast<std::size_t>(index / 64U);
  const std::uint64_t mask = std::uint64_t{1} << (index % 64U);
  const bool previously_active = (words_[word_index] & mask) != 0;
  if (active && !previously_active) {
    words_[word_index] |= mask;
    ++active_count_;
  } else if (!active && previously_active) {
    words_[word_index] &= ~mask;
    --active_count_;
  }
}

bool ActiveBitmap::is_active(std::uint64_t record_id) const {
  if (record_id == 0 || record_id > capacity_ids_) {
    return false;
  }
  const std::uint64_t index = record_id - 1;
  const std::size_t word_index = static_cast<std::size_t>(index / 64U);
  const std::uint64_t mask = std::uint64_t{1} << (index % 64U);
  return (words_[word_index] & mask) != 0;
}

std::vector<std::byte> ActiveBitmap::encode() const {
  std::vector<std::byte> output;
  output.reserve(32 + words_.size() * 8);
  codec::put_u32(output, kMagic);
  codec::put_u32(output, kVersion);
  codec::put_u64(output, capacity_ids_);
  codec::put_u64(output, active_count_);
  codec::put_u64(output, static_cast<std::uint64_t>(words_.size()));
  for (std::uint64_t word : words_) {
    codec::put_u64(output, word);
  }
  const std::uint32_t checksum = crc32_ieee(output);
  codec::put_u32(output, checksum);
  return output;
}

std::optional<ActiveBitmap> ActiveBitmap::decode(std::span<const std::byte> encoded) {
  constexpr std::size_t kHeaderSize = 32;
  constexpr std::size_t kCrcSize = 4;
  if (encoded.size() < kHeaderSize + kCrcSize) {
    return std::nullopt;
  }
  if (codec::get_u32(encoded, 0) != kMagic || codec::get_u32(encoded, 4) != kVersion) {
    return std::nullopt;
  }
  const std::uint64_t capacity = codec::get_u64(encoded, 8);
  const std::uint64_t active_count = codec::get_u64(encoded, 16);
  const std::uint64_t word_count = codec::get_u64(encoded, 24);
  if (word_count == 0 || capacity == 0) {
    return std::nullopt;
  }
  const std::size_t expected_size = kHeaderSize + static_cast<std::size_t>(word_count) * 8 + kCrcSize;
  if (encoded.size() != expected_size) {
    return std::nullopt;
  }
  const std::uint32_t stored_crc = codec::get_u32(encoded, expected_size - kCrcSize);
  const std::uint32_t actual_crc = crc32_ieee(encoded.subspan(0, expected_size - kCrcSize));
  if (stored_crc != actual_crc) {
    return std::nullopt;
  }

  ActiveBitmap bitmap;
  bitmap.capacity_ids_ = capacity;
  bitmap.active_count_ = active_count;
  bitmap.words_.resize(static_cast<std::size_t>(word_count));
  for (std::size_t index = 0; index < word_count; ++index) {
    bitmap.words_[index] = codec::get_u64(encoded, kHeaderSize + index * 8);
  }

  std::uint64_t counted = 0;
  for (std::uint64_t word : bitmap.words_) {
    counted += static_cast<std::uint64_t>(__builtin_popcountll(word));
  }
  if (counted != active_count) {
    return std::nullopt;
  }
  return bitmap;
}

bool ActiveBitmap::operator==(const ActiveBitmap& other) const {
  return capacity_ids_ == other.capacity_ids_ && active_count_ == other.active_count_ &&
         words_ == other.words_;
}

}  // namespace lve
