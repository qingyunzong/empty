#ifndef DIRAUDIT_DIRAUDIT_HPP
#define DIRAUDIT_DIRAUDIT_HPP
//
// diraudit — embeddable auditor for compact binary resource directories.
//
// Audits externally supplied directory blobs before any downstream decoder
// touches them:
//   1. Four-byte table tags must be strictly monotonically increasing.
//   2. Physical [offset, offset+length) payload intervals must not overlap.
//   3. Offset arithmetic is performed in 64 bits so addition can never wrap
//      past the payload boundary.
//   4. Per-table CRC-32 checksums are verified incrementally, segment by
//      segment, with zero padding to a 4-byte boundary.
//
// The library never copies the audited buffer and never reads outside it.
// All failures are reported through AuditStatus; nothing throws.
//
// On-disk layout (all integers big-endian):
//   [0,4)   magic
//   [4,8)   num_tables (uint32)
//   [8,.)   num_tables records, each 16 bytes:
//             tag[4] | checksum u32 | offset u32 | length u32
//
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace diraudit {

inline constexpr std::uint32_t kDefaultMagic = 0x56434F31;  // "VCO1"
inline constexpr std::size_t kHeaderSize = 8;
inline constexpr std::size_t kRecordSize = 16;
inline constexpr std::size_t kChecksumSegmentSize = 4096;

namespace detail {

inline constexpr std::array<std::uint32_t, 256> make_crc_table() noexcept {
  std::array<std::uint32_t, 256> t{};
  for (std::uint32_t i = 0; i < 256; ++i) {
    std::uint32_t c = i;
    for (int k = 0; k < 8; ++k) {
      c = (c & 1u) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
    }
    t[i] = c;
  }
  return t;
}

inline constexpr std::array<std::uint32_t, 256> kCrcTable = make_crc_table();

}  // namespace detail

// Incremental CRC-32 (IEEE polynomial), fed segment by segment.
class Crc32 {
public:
  Crc32() noexcept : state_(0xFFFFFFFFu) {}

  void update(std::span<const std::byte> data) noexcept {
    for (std::byte b : data) {
      state_ = detail::kCrcTable[
                   (state_ ^ static_cast<std::uint8_t>(b)) & 0xFFu] ^
               (state_ >> 8);
    }
  }

  // Appends zero bytes logically (no buffer touched) to reach a 4-byte
  // multiple of total_len, then returns the final checksum.
  [[nodiscard]] std::uint32_t finalize(std::uint64_t total_len) noexcept {
    const std::uint64_t rem = total_len & 3u;
    if (rem != 0) {
      const std::uint64_t pad = 4 - rem;
      for (std::uint64_t i = 0; i < pad; ++i) {
        state_ = detail::kCrcTable[state_ & 0xFFu] ^ (state_ >> 8);
      }
    }
    return state_ ^ 0xFFFFFFFFu;
  }

  // One-shot convenience: checksum of `data` zero-padded to 4 bytes.
  [[nodiscard]] static std::uint32_t of(
      std::span<const std::byte> data) noexcept {
    Crc32 crc;
    crc.update(data);
    return crc.finalize(data.size());
  }

private:
  std::uint32_t state_;
};

enum class AuditError {
  kOk = 0,
  kTruncatedHeader,      // buffer smaller than the fixed header
  kBadMagic,             // magic does not match the expected value
  kRecordTableOverflow,  // num_tables * record size overflows / exceeds buffer
  kTagsNotMonotonic,     // tags not strictly increasing (incl. duplicates)
  kOffsetOverflow,       // offset + length wraps the 32-bit address space
  kRangeOutOfBounds,     // [offset, offset+length) escapes the buffer
  kRangeOverlap,         // two payload intervals intersect
  kChecksumMismatch,     // incremental checksum != stored checksum
};

[[nodiscard]] inline std::string_view to_string(AuditError e) noexcept {
  switch (e) {
    case AuditError::kOk: return "ok";
    case AuditError::kTruncatedHeader: return "truncated header";
    case AuditError::kBadMagic: return "bad magic";
    case AuditError::kRecordTableOverflow: return "record table overflow";
    case AuditError::kTagsNotMonotonic: return "tags not strictly monotonic";
    case AuditError::kOffsetOverflow: return "offset addition overflow";
    case AuditError::kRangeOutOfBounds: return "range out of bounds";
    case AuditError::kRangeOverlap: return "range overlap";
    case AuditError::kChecksumMismatch: return "checksum mismatch";
  }
  return "unknown";
}

struct AuditStatus {
  AuditError code = AuditError::kOk;
  std::size_t record_index = 0;  // offending record when applicable

  [[nodiscard]] bool ok() const noexcept { return code == AuditError::kOk; }
};

struct TableRecord {
  std::array<std::byte, 4> tag{};
  std::uint32_t checksum = 0;
  std::uint32_t offset = 0;
  std::uint32_t length = 0;

  [[nodiscard]] std::string tag_string() const {
    std::string s(4, '\0');
    for (std::size_t i = 0; i < 4; ++i) {
      s[i] = static_cast<char>(tag[i]);
    }
    return s;
  }
};

struct AuditOptions {
  bool check_magic = true;
  std::uint32_t expected_magic = kDefaultMagic;
  bool require_sorted_tags = true;
  bool reject_overlaps = true;
  bool verify_checksums = true;
};

namespace detail {

[[nodiscard]] inline std::uint32_t read_u32_be(
    std::span<const std::byte> buf, std::size_t at) noexcept {
  // Caller guarantees at + 4 <= buf.size().
  return (static_cast<std::uint32_t>(buf[at]) << 24) |
         (static_cast<std::uint32_t>(buf[at + 1]) << 16) |
         (static_cast<std::uint32_t>(buf[at + 2]) << 8) |
         static_cast<std::uint32_t>(buf[at + 3]);
}

[[nodiscard]] inline bool tag_less(
    const std::array<std::byte, 4>& a,
    const std::array<std::byte, 4>& b) noexcept {
  for (std::size_t i = 0; i < 4; ++i) {
    if (a[i] != b[i]) return a[i] < b[i];
  }
  return false;
}

}  // namespace detail

class Directory {
public:
  // Audits `data` and, on success, returns a lightweight view into it.
  // `status` always receives the precise failure (or kOk). Nothing throws.
  [[nodiscard]] static std::optional<Directory> audit(
      std::span<const std::byte> data, AuditStatus& status,
      const AuditOptions& options = {}) noexcept {
    status = {};

    if (data.size() < kHeaderSize) {
      status.code = AuditError::kTruncatedHeader;
      return std::nullopt;
    }
    if (options.check_magic &&
        detail::read_u32_be(data, 0) != options.expected_magic) {
      status.code = AuditError::kBadMagic;
      return std::nullopt;
    }

    const std::uint32_t num_tables = detail::read_u32_be(data, 4);
    // 64-bit arithmetic: the record-table extent can never wrap.
    const std::uint64_t table_bytes =
        static_cast<std::uint64_t>(num_tables) * kRecordSize;
    if (table_bytes > data.size() - kHeaderSize) {
      status.code = AuditError::kRecordTableOverflow;
      return std::nullopt;
    }

    Directory dir;
    dir.data_ = data;
    dir.records_.reserve(num_tables);

    for (std::uint32_t i = 0; i < num_tables; ++i) {
      const std::size_t base =
          kHeaderSize + static_cast<std::size_t>(i) * kRecordSize;
      TableRecord rec;
      for (std::size_t t = 0; t < 4; ++t) rec.tag[t] = data[base + t];
      rec.checksum = detail::read_u32_be(data, base + 4);
      rec.offset = detail::read_u32_be(data, base + 8);
      rec.length = detail::read_u32_be(data, base + 12);

      // Strict monotonicity of tags (rejects duplicates too).
      if (options.require_sorted_tags && !dir.records_.empty() &&
          !detail::tag_less(dir.records_.back().tag, rec.tag)) {
        status.code = AuditError::kTagsNotMonotonic;
        status.record_index = i;
        return std::nullopt;
      }

      // Widened addition: offset + length cannot wrap here.
      const std::uint64_t end =
          static_cast<std::uint64_t>(rec.offset) + rec.length;
      if (end > 0xFFFFFFFFull) {
        status.code = AuditError::kOffsetOverflow;
        status.record_index = i;
        return std::nullopt;
      }
      if (end > data.size()) {
        status.code = AuditError::kRangeOutOfBounds;
        status.record_index = i;
        return std::nullopt;
      }

      dir.records_.push_back(rec);
    }

    if (options.reject_overlaps && !dir.intervals_disjoint(status)) {
      return std::nullopt;
    }
    if (options.verify_checksums && !dir.checksums_match(status)) {
      return std::nullopt;
    }
    return dir;
  }

  [[nodiscard]] std::span<const TableRecord> records() const noexcept {
    return records_;
  }

  // Binary search; only meaningful when tags were required to be sorted.
  [[nodiscard]] const TableRecord* find(std::string_view tag) const noexcept {
    if (tag.size() != 4) return nullptr;
    std::array<std::byte, 4> key{};
    for (std::size_t i = 0; i < 4; ++i) {
      key[i] = static_cast<std::byte>(tag[i]);
    }
    std::size_t lo = 0, hi = records_.size();
    while (lo < hi) {
      const std::size_t mid = lo + (hi - lo) / 2;
      if (detail::tag_less(records_[mid].tag, key)) {
        lo = mid + 1;
      } else {
        hi = mid;
      }
    }
    if (lo < records_.size() && records_[lo].tag == key) {
      return &records_[lo];
    }
    return nullptr;
  }

  // Bounds are already proven by audit(); this never escapes the buffer.
  [[nodiscard]] std::span<const std::byte> payload(
      const TableRecord& rec) const noexcept {
    return data_.subspan(rec.offset, rec.length);
  }

  // Re-verify one table's checksum incrementally, in segments.
  [[nodiscard]] bool verify_payload(const TableRecord& rec) const noexcept {
    Crc32 crc;
    std::span<const std::byte> body = payload(rec);
    std::uint64_t fed = 0;
    while (fed < body.size()) {
      const std::size_t n = static_cast<std::size_t>(std::min<std::uint64_t>(
          kChecksumSegmentSize, body.size() - fed));
      crc.update(body.subspan(static_cast<std::size_t>(fed), n));
      fed += n;
    }
    return crc.finalize(body.size()) == rec.checksum;
  }

private:
  [[nodiscard]] bool intervals_disjoint(AuditStatus& status) const noexcept {
    std::vector<std::size_t> order(records_.size());
    for (std::size_t i = 0; i < order.size(); ++i) order[i] = i;
    std::sort(order.begin(), order.end(), [&](std::size_t a, std::size_t b) {
      return records_[a].offset < records_[b].offset;
    });
    std::uint64_t prev_end = 0;
    bool have_prev = false;
    for (std::size_t idx : order) {
      const TableRecord& r = records_[idx];
      if (r.length == 0) continue;  // empty interval cannot collide
      if (have_prev && static_cast<std::uint64_t>(r.offset) < prev_end) {
        status.code = AuditError::kRangeOverlap;
        status.record_index = idx;
        return false;
      }
      prev_end = static_cast<std::uint64_t>(r.offset) + r.length;
      have_prev = true;
    }
    return true;
  }

  [[nodiscard]] bool checksums_match(AuditStatus& status) const noexcept {
    for (std::size_t i = 0; i < records_.size(); ++i) {
      if (!verify_payload(records_[i])) {
        status.code = AuditError::kChecksumMismatch;
        status.record_index = i;
        return false;
      }
    }
    return true;
  }

  std::span<const std::byte> data_;
  std::vector<TableRecord> records_;
};

}  // namespace diraudit

#endif  // DIRAUDIT_DIRAUDIT_HPP
