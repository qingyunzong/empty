#pragma once

#include "storage.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <vector>

namespace atomwal::fault {

// ---- Media-image mutation primitives used by crash/bit-flip sweeps -------

// Flip `mask` at byte offset `offset` of a log image (silent bit corruption).
inline void xor_byte(std::vector<std::uint8_t>& image, std::size_t offset,
                     std::uint8_t mask) {
  image[offset] = static_cast<std::uint8_t>(image[offset] ^ mask);
}

// Replace one physical block (block_index * block_size) with a fixed pattern,
// simulating a silently corrupted / rewrote block.
inline void overwrite_block(std::vector<std::uint8_t>& image, std::size_t block_index,
                            std::size_t block_size, std::uint8_t fill) {
  const std::size_t start = block_index * block_size;
  const std::size_t end = std::min(image.size(), start + block_size);
  for (std::size_t i = start; i < end; ++i) {
    image[i] = fill;
  }
}

// Return a copy of the first `keep_bytes` of a good image, modelling a power
// loss that persisted only a torn prefix of the in-flight write.
[[nodiscard]] inline std::vector<std::uint8_t> torn_prefix(const std::vector<std::uint8_t>& good,
                                                           std::size_t keep_bytes) {
  if (keep_bytes >= good.size()) {
    return good;
  }
  return std::vector<std::uint8_t>(
      good.begin(), good.begin() + static_cast<std::ptrdiff_t>(keep_bytes));
}

// Locate the record index whose byte range contains `offset` using record
// start offsets supplied by the fixture (start_offsets[i] <= offset < ends).
[[nodiscard]] inline std::size_t record_index_at(
    std::size_t offset, const std::vector<std::uint64_t>& start_offsets,
    const std::vector<std::uint64_t>& end_offsets) {
  for (std::size_t i = 0; i < start_offsets.size(); ++i) {
    if (offset >= start_offsets[i] && offset < end_offsets[i]) {
      return i;
    }
  }
  return start_offsets.size();
}

// Storage decorator that models a crash DURING an append at an absolute media
// offset. When an append would cross crash_offset, only the prefix that fits
// before the crash point is persisted to the backing media and the append
// returns WalError::CrashInjected (the test harness then runs recovery exactly
// as a restart would).
class CrashPointStorage final : public ILogStorage {
public:
  explicit CrashPointStorage(std::uint64_t crash_offset =
                                 std::numeric_limits<std::uint64_t>::max())
      : crash_offset_(crash_offset) {}

  void set_crash_offset(std::uint64_t offset) noexcept { crash_offset_ = offset; }
  [[nodiscard]] bool crashed() const noexcept { return crashed_; }
  [[nodiscard]] const MemoryStorage& media() const noexcept { return media_; }
  [[nodiscard]] MemoryStorage& media() noexcept { return media_; }

  [[nodiscard]] std::uint64_t size() const override { return media_.size(); }

  [[nodiscard]] Status read_at(std::uint64_t offset, std::uint8_t* dst,
                               std::size_t n) const override {
    return media_.read_at(offset, dst, n);
  }

  Status append(const std::uint8_t* data, std::size_t n) override {
    const std::uint64_t current = media_.size();
    if (!crashed_ && crash_offset_ < current + n) {
      // Crash lands inside this append: persist only the bytes before it.
      std::uint64_t kept = 0;
      if (crash_offset_ > current) {
        kept = crash_offset_ - current;
      }
      const std::size_t kept_bytes = static_cast<std::size_t>(std::min<std::uint64_t>(kept, n));
      if (kept_bytes > 0) {
        Status persisted = media_.append(data, kept_bytes);
        if (!persisted.ok()) {
          return persisted;
        }
      }
      crashed_ = true;
      return Status::failure(WalError::CrashInjected,
                             "simulated power loss at media offset");
    }
    return media_.append(data, n);
  }

  Status truncate(std::uint64_t new_size) override { return media_.truncate(new_size); }
  Status sync() override { return media_.sync(); }

private:
  MemoryStorage media_;
  std::uint64_t crash_offset_;
  bool crashed_ = false;
};

}  // namespace atomwal::fault
