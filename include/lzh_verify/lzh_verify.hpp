// SPDX-License-Identifier: MIT
//
// lzh_verify - read-only LHA/LZH archive header parsing and verification.
//
// The library operates on caller-owned byte spans: it never allocates,
// never writes through the input pointer, never throws, and contains no
// mutable global state. Every multi-byte load is bounds-checked and uses
// std::memcpy, so parsing is safe under AddressSanitizer/UBSan and is
// reentrant for concurrent use on independent inputs.

#ifndef LZH_VERIFY_LZH_VERIFY_HPP
#define LZH_VERIFY_LZH_VERIFY_HPP

#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

namespace lzh_verify {

// LHA header generation reported by an entry.
enum class HeaderLevel : std::uint8_t {
    level0 = 0,
    level1 = 1,
    level2 = 2,
};

// Result of a parse or verification operation. kOk is the only success code.
enum class ErrorCode : std::uint8_t {
    kOk = 0,
    kTruncated,             // fewer bytes present than the header claims
    kBadHeaderSize,         // size field inconsistent with fixed fields
    kBadLevel,              // level byte is neither 0, 1 nor 2
    kBadMethod,             // compression method string is malformed
    kUnknownMethod,         // method is well-formed but not allow-listed
    kBadReservedByte,       // Level 2 reserved byte is not 0x20
    kEmptyFilename,         // filename length is zero (or zero payload)
    kBadHeaderChecksum,     // Level 0/1 octet sum or Level 2 CRC16 mismatch
    kBadExtChain,           // extended header chain is malformed
    kExtChainCycle,         // chain does not shrink / cannot terminate
    kPackedOutOfBounds,     // declared packed size runs past the physical end
    kBadStoredCrc,          // stored (-lh0-) payload CRC16 does not match
    kCallbackAborted,       // user callback requested early termination
    kUnrecognized,          // bytes do not form any known LHA header
    kTrailingBytes,         // strict mode: bytes remain after the last entry
};

// Optional relaxations. The default configuration is maximally strict.
enum VerifyFlags : std::uint32_t {
    kFlagNone = 0,
    // Accept any structurally valid five-byte -xxx- method token instead of
    // the allow-listed -lh0-/-lh4-/-lh5-/-lh6-/-lh7-/... set.
    kFlagAllowUnknownMethods = 1u << 0,
    // Ignore bytes following the final entry instead of flagging them.
    kFlagAllowTrailingBytes = 1u << 1,
    // Accept Level 2 reserved byte values other than the canonical 0x20.
    kFlagRelaxReservedByte = 1u << 2,
    // Verify the CRC16 of stored (-lh0-) packed payloads against the header.
    kFlagVerifyStoredCrc = 1u << 3,
};

// Parse outcome. On success error == ErrorCode::kOk and entry is populated.
struct EntryInfo {
    std::uint64_t header_offset = 0;   // absolute offset of the entry header
    std::uint64_t packed_offset = 0;   // absolute offset of the packed data
    std::uint32_t header_size = 0;     // total bytes consumed by the header
    std::uint32_t packed_size = 0;     // declared packed data length
    std::uint64_t original_size = 0;   // declared uncompressed length
    std::uint16_t crc16 = 0;           // header-declared data CRC16
    HeaderLevel level = HeaderLevel::level0;
    char method[6] = {};               // NUL-terminated, e.g. "-lh5-"
    std::string_view filename;         // points into the input span
    bool directory = false;            // filename ends with '/' or '\\'
    bool stored = false;               // true when method is "-lh0-"
};

struct ParseResult {
    ErrorCode error = ErrorCode::kOk;
    EntryInfo entry{};
    // Byte offset at which the parse failure was detected (0 when kOk).
    std::uint64_t error_offset = 0;
};

struct VerifyResult {
    ErrorCode error = ErrorCode::kOk;
    std::size_t entries = 0;
    std::uint64_t bytes_visited = 0;   // header + packed bytes validated
    std::uint64_t error_offset = 0;
};

// Invoked once per fully verified entry. Returning false aborts the walk and
// makes verify_archive report ErrorCode::kCallbackAborted.
using EntryCallback = bool (*)(const EntryInfo& entry, void* user_data);

// Human-readable description of an error code; never returns nullptr.
[[nodiscard]] const char* error_message(ErrorCode error) noexcept;

// Parse exactly one LHA header beginning at buffer.front().
//
// buffer        bytes available at the candidate header position
// archive_end   physical end-of-file offset relative to the full archive;
//               packed data overflow is checked against this boundary.
// base_offset   absolute archive offset of buffer.front() for reporting.
// flags         VerifyFlags bitmask.
[[nodiscard]] ParseResult parse_header(
    std::span<const std::byte> buffer,
    std::uint64_t archive_end,
    std::uint64_t base_offset = 0,
    std::uint32_t flags = kFlagVerifyStoredCrc) noexcept;

// Walk every entry in an archive, validating headers, extended chains and
// (optionally) stored payload CRCs. No heap activity is performed.
[[nodiscard]] VerifyResult verify_archive(
    std::span<const std::byte> archive,
    std::uint32_t flags = kFlagVerifyStoredCrc,
    EntryCallback callback = nullptr,
    void* user_data = nullptr) noexcept;

// Convenience overload for raw pointer/length callers.
[[nodiscard]] VerifyResult verify_archive(
    const void* data,
    std::size_t size,
    std::uint32_t flags = kFlagVerifyStoredCrc,
    EntryCallback callback = nullptr,
    void* user_data = nullptr) noexcept;

// LHA CRC-16/ARC (poly 0xA001 reflected, init 0) over arbitrary bytes.
[[nodiscard]] std::uint16_t crc16(
    std::span<const std::byte> data,
    std::uint16_t seed = 0) noexcept;

[[nodiscard]] std::uint16_t crc16(
    const void* data,
    std::size_t size,
    std::uint16_t seed = 0) noexcept;

// Level 0/1 header octet checksum (sum modulo 256) over arbitrary bytes.
[[nodiscard]] std::uint8_t checksum8(
    std::span<const std::byte> data) noexcept;

}  // namespace lzh_verify

#endif  // LZH_VERIFY_LZH_VERIFY_HPP
