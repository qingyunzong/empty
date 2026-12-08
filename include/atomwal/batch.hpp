#pragma once

#include "result.hpp"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <string>
#include <vector>

namespace atomwal {

// Logical operation carried by one batch entry.
enum class Op : std::uint8_t {
  Put = 1,
  Delete = 2,
};

struct Entry {
  Op op = Op::Put;
  std::string key;
  std::string value;  // empty for Delete

  [[nodiscard]] bool operator==(const Entry&) const = default;
};

// Explicit little-endian primitives so the on-disk format is independent of
// host endianness and alignment.
inline void put_u16le(std::uint8_t* out, std::uint16_t value) noexcept {
  out[0] = static_cast<std::uint8_t>(value & 0xFFu);
  out[1] = static_cast<std::uint8_t>((value >> 8) & 0xFFu);
}

inline void put_u32le(std::uint8_t* out, std::uint32_t value) noexcept {
  out[0] = static_cast<std::uint8_t>(value & 0xFFu);
  out[1] = static_cast<std::uint8_t>((value >> 8) & 0xFFu);
  out[2] = static_cast<std::uint8_t>((value >> 16) & 0xFFu);
  out[3] = static_cast<std::uint8_t>((value >> 24) & 0xFFu);
}

inline void put_u64le(std::uint8_t* out, std::uint64_t value) noexcept {
  for (int i = 0; i < 8; ++i) {
    out[i] = static_cast<std::uint8_t>((value >> (8 * i)) & 0xFFu);
  }
}

[[nodiscard]] inline std::uint16_t get_u16le(const std::uint8_t* in) noexcept {
  return static_cast<std::uint16_t>(static_cast<std::uint16_t>(in[0]) |
                                    (static_cast<std::uint16_t>(in[1]) << 8));
}

[[nodiscard]] inline std::uint32_t get_u32le(const std::uint8_t* in) noexcept {
  return static_cast<std::uint32_t>(in[0]) |
         (static_cast<std::uint32_t>(in[1]) << 8) |
         (static_cast<std::uint32_t>(in[2]) << 16) |
         (static_cast<std::uint32_t>(in[3]) << 24);
}

[[nodiscard]] inline std::uint64_t get_u64le(const std::uint8_t* in) noexcept {
  std::uint64_t value = 0;
  for (int i = 0; i < 8; ++i) {
    value |= static_cast<std::uint64_t>(in[i]) << (8 * i);
  }
  return value;
}

// A multi-key composite write batch. Entries are ordered and replay in order.
class WriteBatch {
public:
  static constexpr std::uint64_t kDefaultMaxPayloadBytes = 64ull * 1024 * 1024;

  WriteBatch() = default;
  explicit WriteBatch(std::vector<Entry> entries) : entries_(std::move(entries)) {}

  WriteBatch& put(std::string key, std::string value) {
    entries_.push_back(Entry{Op::Put, std::move(key), std::move(value)});
    return *this;
  }

  WriteBatch& erase(std::string key) {
    entries_.push_back(Entry{Op::Delete, std::move(key), {}});
    return *this;
  }

  [[nodiscard]] const std::vector<Entry>& entries() const noexcept { return entries_; }
  [[nodiscard]] std::uint32_t entry_count() const {
    return static_cast<std::uint32_t>(entries_.size());
  }
  [[nodiscard]] bool empty() const noexcept { return entries_.empty(); }

  // Exact encoded payload size: sum over entries of
  //   u8 op + u32 key_len + u32 value_len + key + value.
  // Returns false on count/length overflow or beyond max_payload.
  [[nodiscard]] bool encoded_size(std::uint64_t& size,
                                 std::uint64_t max_payload = kDefaultMaxPayloadBytes) const {
    std::uint64_t total = 0;
    if (entries_.size() > std::numeric_limits<std::uint32_t>::max()) {
      return false;
    }
    for (const Entry& entry : entries_) {
      if (entry.key.size() > std::numeric_limits<std::uint32_t>::max() ||
          entry.value.size() > std::numeric_limits<std::uint32_t>::max()) {
        return false;
      }
      const std::uint64_t entry_size =
          1ull + 4ull + 4ull + static_cast<std::uint64_t>(entry.key.size()) +
          static_cast<std::uint64_t>(entry.value.size());
      if (entry_size > max_payload - total) {
        return false;
      }
      total += entry_size;
    }
    size = total;
    return true;
  }

  // Serialize every entry into out (appended). The result is the payload
  // segment protected by the payload CRC.
  [[nodiscard]] bool encode_payload(std::vector<std::uint8_t>& out,
                                   std::uint64_t max_payload =
                                       kDefaultMaxPayloadBytes) const {
    std::uint64_t needed = 0;
    if (!encoded_size(needed, max_payload)) {
      return false;
    }
    const std::size_t old_size = out.size();
    out.resize(old_size + static_cast<std::size_t>(needed));
    std::uint8_t* cursor = out.data() + old_size;
    for (const Entry& entry : entries_) {
      *cursor++ = static_cast<std::uint8_t>(entry.op);
      put_u32le(cursor, static_cast<std::uint32_t>(entry.key.size()));
      cursor += 4;
      put_u32le(cursor, static_cast<std::uint32_t>(entry.value.size()));
      cursor += 4;
      std::memcpy(cursor, entry.key.data(), entry.key.size());
      cursor += entry.key.size();
      std::memcpy(cursor, entry.value.data(), entry.value.size());
      cursor += entry.value.size();
    }
    return true;
  }

  // Strict decoder. Guarantees:
  //   * exactly expected_count entries are parsed;
  //   * every length stays inside the buffer (no overflow / over-read);
  //   * op codes are known and Delete carries an empty value;
  //   * the buffer is consumed exactly (no trailing bytes).
  // On failure `reason` (when non-null) receives the precise error code and
  // `out` is left unspecified.
  [[nodiscard]] static bool decode_payload(const std::uint8_t* data, std::size_t length,
                                          std::uint32_t expected_count, WriteBatch& out,
                                          WalError* reason = nullptr) {
    auto fail = [&](WalError code) -> bool {
      if (reason != nullptr) {
        *reason = code;
      }
      return false;
    };
    if (data == nullptr && length != 0) {
      return fail(WalError::InvalidArgument);
    }

    // Every entry needs at least 9 fixed bytes, so an absurd count cannot
    // drive a huge reservation.
    if (static_cast<std::uint64_t>(expected_count) * 9ull >
        static_cast<std::uint64_t>(length) + 8ull) {
      return fail(WalError::EntryCountMismatch);
    }

    std::vector<Entry> parsed;
    parsed.reserve(static_cast<std::size_t>(expected_count));

    std::size_t pos = 0;
    auto need = [&](std::size_t bytes) -> bool { return pos + bytes <= length; };

    for (std::uint32_t index = 0; index < expected_count; ++index) {
      if (!need(9)) {
        // The declared entry count exceeds what the payload can contain.
        return fail(WalError::EntryCountMismatch);
      }
      const Op op = static_cast<Op>(data[pos]);
      if (op != Op::Put && op != Op::Delete) {
        return fail(WalError::UnknownOp);
      }
      pos += 1;
      const std::uint32_t key_len = get_u32le(data + pos);
      pos += 4;
      const std::uint32_t value_len = get_u32le(data + pos);
      pos += 4;

      const std::size_t key_size = static_cast<std::size_t>(key_len);
      const std::size_t value_size = static_cast<std::size_t>(value_len);
      if (key_size > length - pos || value_size > length - pos - key_size) {
        return fail(WalError::TruncatedRecord);
      }
      if (op == Op::Delete && value_len != 0) {
        return fail(WalError::BadEntryEncoding);
      }

      Entry entry;
      entry.op = op;
      entry.key.assign(reinterpret_cast<const char*>(data + pos), key_size);
      pos += key_size;
      entry.value.assign(reinterpret_cast<const char*>(data + pos), value_size);
      pos += value_size;
      parsed.push_back(std::move(entry));
    }

    if (pos != length) {
      return fail(WalError::EntryCountMismatch);
    }

    out = WriteBatch{std::move(parsed)};
    if (reason != nullptr) {
      *reason = WalError::Ok;
    }
    return true;
  }

private:
  std::vector<Entry> entries_;
};

}  // namespace atomwal
