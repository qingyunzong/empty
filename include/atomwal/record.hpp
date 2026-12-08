#pragma once

#include "batch.hpp"
#include "crc32c.hpp"
#include "result.hpp"

#include <cstdint>
#include <limits>
#include <vector>

namespace atomwal {

// On-disk WriteBatch record (logical unit appended to the WAL):
//
//   +--------------------------- 40 bytes, fixed header segment -----------+
//   | off  size field                                                      |
//   | 0    4   magic       u32 LE = 0x314C5741 ('A','W','L','1')          |
//   | 4    2   version     u16 LE = 1                                     |
//   | 6    2   header_len  u16 LE = 40                                    |
//   | 8    8   batch_id    u64 LE (monotonic, assigned by WalWriter)       |
//   | 16   8   payload_len u64 LE (exact byte length of payload segment)   |
//   | 24   4   entry_count u32 LE                                         |
//   | 28   4   flags       u32 LE (0 for v1)                              |
//   | 32   4   header_crc  u32 LE = CRC32C(header bytes [0,32))           |
//   | 36   4   payload_crc u32 LE = CRC32C(payload segment)              |
//   +----------------------------------------------------------------------+
//   | payload segment: concatenated encoded Entry records (see batch.hpp)   |
//   +----------------------------------------------------------------------+
//
// The record may span any number of physical blocks: framing is byte-stream
// based and every byte belongs to one of the two checksum-protected segments.
constexpr std::uint32_t kRecordMagic = 0x314C5741u;
constexpr std::uint16_t kRecordVersion = 1;
constexpr std::uint16_t kHeaderSize = 40;
constexpr std::uint32_t kRecordFlagsV1 = 0;

static_assert(kHeaderSize == 40, "header layout must stay 40 bytes");

struct BatchHeader {
  std::uint64_t batch_id = 0;
  std::uint64_t payload_len = 0;
  std::uint32_t entry_count = 0;
  std::uint32_t flags = kRecordFlagsV1;
  std::uint32_t header_crc = 0;
  std::uint32_t payload_crc = 0;
};

// Write the header fields without computing checksums (the caller fills
// header_crc / payload_crc afterwards via encode_header_checksums).
inline void encode_header_raw(std::uint8_t out[kHeaderSize], const BatchHeader& header) {
  put_u32le(out + 0, kRecordMagic);
  put_u16le(out + 4, kRecordVersion);
  put_u16le(out + 6, kHeaderSize);
  put_u64le(out + 8, header.batch_id);
  put_u64le(out + 16, header.payload_len);
  put_u32le(out + 24, header.entry_count);
  put_u32le(out + 28, header.flags);
  put_u32le(out + 32, header.header_crc);
  put_u32le(out + 36, header.payload_crc);
}

// Validate the fixed header segment including its independent CRC.
// Returns WalError::Ok only when magic/version/length/flags and header_crc
// all agree. On failure `reason` carries the first detected problem.
[[nodiscard]] inline WalError validate_header_bytes(const std::uint8_t raw[kHeaderSize],
                                                  BatchHeader& header) {
  if (get_u32le(raw + 0) != kRecordMagic) {
    return WalError::BadMagic;
  }
  if (get_u16le(raw + 4) != kRecordVersion) {
    return WalError::UnsupportedVersion;
  }
  if (get_u16le(raw + 6) != kHeaderSize) {
    return WalError::BadHeaderLength;
  }
  header.batch_id = get_u64le(raw + 8);
  header.payload_len = get_u64le(raw + 16);
  header.entry_count = get_u32le(raw + 24);
  header.flags = get_u32le(raw + 28);
  header.header_crc = get_u32le(raw + 32);
  header.payload_crc = get_u32le(raw + 36);

  if (header.flags != kRecordFlagsV1) {
    return WalError::UnsupportedFlags;
  }

  const std::uint32_t expected_header_crc = crc32c(raw, 32);
  if (expected_header_crc != header.header_crc) {
    return WalError::HeaderCrcMismatch;
  }
  return WalError::Ok;
}

// Build one complete, self-contained record for a batch. The returned vector
// is exactly the byte range a WalWriter appends atomically (as one append
// call) to the log storage.
[[nodiscard]] inline Status build_record(std::uint64_t batch_id, const WriteBatch& batch,
                                         std::vector<std::uint8_t>& record,
                                         std::uint64_t max_payload =
                                             WriteBatch::kDefaultMaxPayloadBytes) {
  std::vector<std::uint8_t> payload;
  if (!batch.encode_payload(payload, max_payload)) {
    std::uint64_t needed = 0;
    if (!batch.encoded_size(needed, std::numeric_limits<std::uint64_t>::max())) {
      return Status::failure(WalError::LengthOverflow,
                             "batch entry count or length exceeds 32-bit field");
    }
    return Status::failure(WalError::PayloadTooLarge,
                           "batch payload exceeds configured maximum");
  }

  BatchHeader header;
  header.batch_id = batch_id;
  header.payload_len = payload.size();
  header.entry_count = batch.entry_count();
  header.flags = kRecordFlagsV1;
  header.header_crc = 0;
  header.payload_crc = crc32c(payload);

  std::uint8_t raw[kHeaderSize] = {};
  encode_header_raw(raw, header);
  header.header_crc = crc32c(raw, 32);
  put_u32le(raw + 32, header.header_crc);
  // payload_crc was already serialized as zero in the raw header; rewrite it.
  put_u32le(raw + 36, header.payload_crc);

  record.clear();
  record.reserve(static_cast<std::size_t>(kHeaderSize) + payload.size());
  record.insert(record.end(), raw, raw + kHeaderSize);
  record.insert(record.end(), payload.begin(), payload.end());
  return Status::success();
}

// Total encoded record size (header + payload) for a batch, or false if the
// payload cannot be encoded.
[[nodiscard]] inline bool record_size(const WriteBatch& batch, std::uint64_t& total,
                                     std::uint64_t max_payload =
                                         WriteBatch::kDefaultMaxPayloadBytes) {
  std::uint64_t payload = 0;
  if (!batch.encoded_size(payload, max_payload)) {
    return false;
  }
  total = static_cast<std::uint64_t>(kHeaderSize) + payload;
  return true;
}

}  // namespace atomwal
