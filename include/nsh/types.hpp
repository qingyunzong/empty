#pragma once

#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

namespace nsh {

// RFC 8300 Section 2.4: supported Metadata Types.
enum class MdType : uint8_t {
    Reserved = 0x0,
    FixedLength = 0x1,
    VariableLength = 0x2,
};

// RFC 8300 Section 2.6: Next Protocol values carried after the NSH.
enum class NextProtocol : uint8_t {
    Ipv4 = 1,
    Ipv6 = 2,
    Ethernet = 3,
    Nsh = 4,
    Mpls = 5,
    None = 0xFE,
};

// NSH protocol version (RFC 8300 defines version 0).
inline constexpr uint8_t kVersion = 0x0;

// Base Header and Service Path Header fixed widths (RFC 8300 Sections 2.2/2.3).
inline constexpr std::size_t kBaseHeaderBytes = 4;
inline constexpr std::size_t kPathHeaderBytes = 4;

// Field limits derived from the on-wire bit widths.
inline constexpr uint32_t kMaxSpi = 0x00FFFFFFu;  // 24-bit Service Path Identifier
inline constexpr uint8_t kMaxSi = 0xFF;           // 8-bit Service Index
inline constexpr uint8_t kMaxTtl = 0x3F;          // 6-bit Time To Live
inline constexpr uint8_t kMaxLengthWords = 0x3F;  // 6-bit Length, in 4-byte words
inline constexpr uint8_t kMaxMdType = 0x0F;       // 4-bit MD Type
inline constexpr uint8_t kMaxTlvType = 0x7F;      // 7-bit TLV Type

// RFC 8300 Section 2.5.1: the TLV Length field is 5 bits and counts the
// variable metadata in bytes; each TLV is padded to a 4-byte boundary.
inline constexpr uint8_t kMaxTlvPayloadBytes = 0x1F;

// Error codes returned by the data-plane library. No exceptions are used on
// the hot path so the code is safe to embed in a virtual switch.
enum class NshError {
    Ok,
    BufferTooSmall,
    Truncated,
    UnsupportedVersion,
    UnsupportedMdType,
    InvalidLength,
    InvalidField,
    TlvPayloadTooLarge,
    CriticalUnknownMetadata,
    TtlExpired,
    ServiceIndexExpired,
    NoForwardingEntry,
    ChainEnd,
};

const char* error_name(NshError error) noexcept;

// Minimal Result wrapper used in place of C++20 std::expected.
template <typename T>
class Result {
public:
    Result(T value) : error_(NshError::Ok), value_(std::move(value)) {}
    Result(NshError error) : error_(error) {}  // NOLINT(google-explicit-constructor)

    explicit operator bool() const noexcept { return error_ == NshError::Ok; }
    NshError error() const noexcept { return error_; }
    const T& value() const noexcept { return value_; }
    T& value() noexcept { return value_; }

private:
    NshError error_;
    T value_{};
};

// Status-only Result where success is encoded solely by the error code.
class Status {
public:
    Status() = default;
    Status(NshError error) noexcept : error_(error) {}  // NOLINT(google-explicit-constructor)

    explicit operator bool() const noexcept { return error_ == NshError::Ok; }
    NshError error() const noexcept { return error_; }

private:
    NshError error_ = NshError::Ok;
};

// RFC 8300 Section 2.2 Base Header fields. The four unassigned (U) bits in the
// second byte are carried transparently; senders MUST clear them on the wire.
struct BaseHeader {
    uint8_t version = kVersion;
    bool oam = false;
    bool unassigned = false;    // single U flag in byte 0
    uint8_t ttl = kMaxTtl;
    uint8_t length_words = 0;   // total NSH length in 4-byte words
    MdType md_type = MdType::FixedLength;
    NextProtocol next_protocol = NextProtocol::Ipv4;
};

// RFC 8300 Section 2.3 Service Path Header.
struct ServicePathHeader {
    uint32_t spi = 0;           // 24 bits
    uint8_t service_index = 0;  // 8 bits
};

// RFC 8300 Section 2.5.1 variable-length Context Header (MD Type 2).
//
// Wire layout of the mandatory 4-byte TLV header (network byte order):
//   0                   1                   2                   3
//   0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1
//  +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
//  |      Metadata Class (16)      |        Type (7)        |C| R R R | Length (5) |
//  +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
//
// The 1-bit flag is named "unassigned (U)" in RFC 8300 but is historically
// the Critical (C) bit: when set, a node that does not recognize the
// (Class, Type) pair MUST reject the packet instead of forwarding it.
struct ContextTlv {
    uint16_t metadata_class = 0;
    uint8_t type = 0;
    bool critical = false;
    std::vector<uint8_t> payload;

    std::size_t payload_size() const noexcept { return payload.size(); }
    std::size_t padded_size() const noexcept { return (payload.size() + 3u) & ~std::size_t{3u}; }
    std::size_t total_size() const noexcept { return 4u + padded_size(); }
};

}  // namespace nsh
