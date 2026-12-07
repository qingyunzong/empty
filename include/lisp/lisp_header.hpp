// SPDX-License-Identifier: MIT
//
// LISP data-plane 8-octet header codec (RFC 9300 header layout with the
// RFC 9302 Map-Version encoding; the historical RFC 6830/6834 field names
// are supported as well).
//
// Wire layout (network/big-endian order):
//
//   0                   1                   2                   3
//   0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1
//  +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
//  |N|L|E|V|I|R|K|K|          Nonce / Map-Version (24 bits)        |
//  +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
//  |                 Instance ID / Locator-Status-Bits             |
//  +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
//
// The 24-bit middle word is overloaded exactly as in the RFC:
//   * V = 0: it is the 24-bit Nonce (used when N = 1; zero otherwise).
//   * V = 1: it carries Source Map-Version in the high 12 bits and
//     Destination Map-Version in the low 12 bits (RFC 9302).
// The final 32-bit word carries the Locator-Status-Bits when L = 1 (bit
// ordinal 0 is the least significant bit); the I bit is preserved for the
// Instance-ID extension.
#pragma once

#include <array>
#include <cstdint>
#include <string>

#include "version.hpp"

namespace lisp {

constexpr size_t kLispHeaderSize = 8;

// Byte 0 flag positions (RFC 9300: N L E V I R K K, MSB first).
constexpr uint8_t kHdrFlagN = 0x80;  // Nonce present
constexpr uint8_t kHdrFlagL = 0x40;  // Locator-Status-Bits present
constexpr uint8_t kHdrFlagE = 0x20;  // Echo-Nonce request
constexpr uint8_t kHdrFlagV = 0x10;  // Map-Version present
constexpr uint8_t kHdrFlagI = 0x08;  // Instance ID present
constexpr uint8_t kHdrFlagR = 0x04;  // Reserved (R)
constexpr uint8_t kHdrFlagKkMask = 0x03;  // Key-ID (KK, RFC 8061)
constexpr uint8_t kHdrCoreFlagsMask = 0xF8;  // N/L/E/V/I

constexpr uint32_t kNonceMask24 = 0x00FFFFFFu;

struct LispHeader {
    // Core flags.
    bool n = false;
    bool l = false;
    bool e = false;
    bool v = false;
    bool i = false;

    // Low three bits of byte 0: R bit (bit 2) and 2-bit KK key id.
    uint8_t low_flags = 0;  // only bits 0..2 are transmitted

    // 24-bit Nonce (valid in the V = 0 interpretation).
    uint32_t nonce = 0;

    // 12-bit Source / Destination Map-Version (valid when V = 1).
    uint16_t source_map_version = 0;
    uint16_t dest_map_version = 0;

    // 32-bit Locator-Status-Bits.
    uint32_t locator_status_bits = 0;

    uint8_t flags_byte() const;
    void set_core_flags(uint8_t flags_byte);

    // Serialize into an 8-byte network-order buffer.  Fields wider than their
    // wire width are masked.
    void encode(uint8_t out[kLispHeaderSize]) const;
    std::array<uint8_t, kLispHeaderSize> bytes() const;

    // Parse an 8-byte network-order buffer.  The middle word is interpreted
    // according to the V flag as described above.
    static LispHeader decode(const uint8_t in[kLispHeaderSize]);
    static LispHeader decode(const std::array<uint8_t, kLispHeaderSize>& in);

    // Locator-Status-Bit helpers (ordinal 0..31, numbered from LSB).
    void set_status_bit(unsigned ordinal, bool up);
    bool status_bit(unsigned ordinal) const;

    std::string to_hex() const;
};

// Convenience constructors for the two common wire interpretations.
LispHeader make_nonce_header(uint32_t nonce, bool echo_request = false,
                             uint32_t locator_status_bits = 0, bool with_lsb = false);

LispHeader make_version_header(uint16_t source_version, uint16_t dest_version,
                               uint32_t locator_status_bits = 0, bool with_lsb = true);

}  // namespace lisp
