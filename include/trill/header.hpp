#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "trill/common.hpp"

namespace trill {

// Size of the base TRILL header in bytes (RFC 6325 Section 2.2).
constexpr std::size_t kTrillHeaderSize = 6;
constexpr std::uint8_t kTrillVersion = 0;
constexpr std::uint8_t kMaxHopCount = 0x3F;  // 6-bit hop count field.

enum class HeaderError {
    kNone,
    kBufferTooSmall,
    kBadVersion,
    kBadOpLength,
    kHopCountZero,
    kReservedEgressNickname,
    kReservedIngressNickname,
};

const char* toString(HeaderError error) noexcept;

// In-memory representation of the six-byte TRILL header.
struct TrillHeader {
    std::uint8_t version = kTrillVersion;
    std::uint8_t reserved = 0;       // Reserved single bit beside M.
    bool multicast = false;          // M bit.
    std::uint8_t opLength = 0;       // Options length in 4-byte chunks.
    std::uint8_t hopCount = 0;       // 6 bits, 1..63.
    Nickname egressNickname = 0;     // Egress RBridge (or distribution-tree root).
    Nickname ingressNickname = 0;    // Ingress RBridge.

    std::size_t optionsSize() const noexcept {
        return static_cast<std::size_t>(opLength) * 4u;
    }
};

// Serializes the header into exactly six big-endian bytes.
// Returns kNone on success or a validation error without touching `out`.
HeaderError encodeHeader(const TrillHeader& header, std::uint8_t* out,
                         std::size_t outSize) noexcept;

std::vector<std::uint8_t> encodeHeader(const TrillHeader& header);

// Parses six big-endian bytes, rejecting bad versions, oversized option
// lengths, zero hop counts and reserved nicknames.
HeaderError decodeHeader(const std::uint8_t* data, std::size_t size,
                         TrillHeader& header) noexcept;

HeaderError decodeHeader(const std::vector<std::uint8_t>& data,
                         TrillHeader& header) noexcept;

// Performs the per-hop forwarding action on an encoded frame. The first six
// bytes must already hold a valid TRILL header. The hop count is decremented
// in place; the frame must be dropped when the result is zero.
HeaderError decrementHopCount(std::uint8_t* frame, std::size_t size) noexcept;

}  // namespace trill
