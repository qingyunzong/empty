#pragma once

#include <cstdint>
#include <optional>
#include <span>
#include <vector>

namespace lve {

// Dynamic one-bit-per-record active-reference bitmap.
// Record ids are one-based; bit (id - 1) is the reference for that record.
class ActiveBitmap {
public:
  ActiveBitmap() = default;
  explicit ActiveBitmap(std::uint64_t maximum_record_id);

  void reserve_ids(std::uint64_t maximum_record_id);
  void set(std::uint64_t record_id, bool active);
  bool is_active(std::uint64_t record_id) const;
  std::uint64_t active_count() const noexcept { return active_count_; }
  std::uint64_t capacity_ids() const noexcept { return capacity_ids_; }
  std::uint64_t word_count() const noexcept { return words_.size(); }

  std::vector<std::byte> encode() const;
  static std::optional<ActiveBitmap> decode(std::span<const std::byte> encoded);

  bool operator==(const ActiveBitmap& other) const;

private:
  static constexpr std::uint32_t kMagic = 0x424D564C;  // "LVMB" little-endian
  static constexpr std::uint32_t kVersion = 1;

  std::vector<std::uint64_t> words_;
  std::uint64_t capacity_ids_ = 0;
  std::uint64_t active_count_ = 0;
};

}  // namespace lve
