#pragma once

#include "per/bit_buffer.hpp"

#include <cstdint>
#include <string>
#include <vector>

namespace per {

// PER variant. The two variants are not wire-interoperable (X.691 7.8).
enum class Mode {
    Aligned,    // BASIC-PER ALIGNED (APER): octet alignment at specified points
    Unaligned    // BASIC-PER UNALIGNED (UPER): no padding, every bit is used
};

const char* modeName(Mode mode);

// Parses "aligned"/"aper"/"ap" and "unaligned"/"uper"/"up" (case-insensitive).
Mode modeFromString(const std::string& text);

// Smallest unsigned width `w` such that 2^w >= range (range >= 1).
unsigned ceilLog2(uint64_t range);

// Minimal number of big-endian octets needed to represent `value` (>= 1 for 0).
unsigned minimalOctetCount(uint64_t value);

// ---------------------------------------------------------------------------
// ITU-T X.691 11.5: constrained whole number.
//
// With R = upper - lower + 1:
//   R == 1                 -> zero bits (value must equal lower)
//   UNALIGNED              -> ceil(log2 R) bits holding value - lower
//   ALIGNED, R <= 255     -> ceil(log2 R) bits, packed without alignment
//   ALIGNED, R == 256      -> octet-align, then one octet
//   ALIGNED, 257 <= R <= 65536 -> octet-align, then two big-endian octets
//   ALIGNED, R > 65536     -> length determinant of the minimal octet count,
//                            octet-align, then minimal big-endian offset
// ---------------------------------------------------------------------------
void writeConstrainedInteger(BitWriter& writer, Mode mode,
                             int64_t value, int64_t lower, int64_t upper);

int64_t readConstrainedInteger(BitReader& reader, Mode mode,
                                int64_t lower, int64_t upper);

// ---------------------------------------------------------------------------
// ITU-T X.691 11.9: general length determinant for unconstrained /
// semi-constrained lengths, counting octets.
//   n < 128        : 1 octet  0xxxxxxx
//   128 <= n < 16384 : 2 octets 10xxxxxx xxxxxxxx
//   n >= 16384     : fragment markers 11000000|m (m = 1..4, each standing
//                    for m*16384 octets) followed by the tail determinant;
//                    an exact multiple of 16384 ends with the 0x00 tail.
// ---------------------------------------------------------------------------
void writeLengthDeterminant(BitWriter& writer, uint64_t length);

uint64_t readLengthDeterminant(BitReader& reader);

// ---------------------------------------------------------------------------
// ITU-T X.691 11.6: normally small non-negative whole number.
//   n <= 63  : 7 bits 0 xxxxxx (marker 0 plus the raw 6-bit value)
//   n >= 64  : marker bit 1 followed by a semi-constrained non-negative
//              integer (length determinant + [ALIGNED: align] + minimal BE)
// Used for extensible CHOICE extension ordinals (numbering restarts at 0).
// ---------------------------------------------------------------------------
void writeSmallNonNegative(BitWriter& writer, Mode mode, uint64_t value);

uint64_t readSmallNonNegative(BitReader& reader, Mode mode);

// ---------------------------------------------------------------------------
// ITU-T X.691 11.8 / asn1c uper_get_nslength: normally small length with
// lower bound 1.
//   1 <= n <= 64 : 7 bits 0 xxxxxx holding (n - 1)
//   n >= 65      : marker bit 1 followed by the general length determinant
// Used for the extension-addition bitmap count of extensible SEQUENCE/SET.
// ---------------------------------------------------------------------------
void writeSmallLength(BitWriter& writer, uint64_t length);

uint64_t readSmallLength(BitReader& reader);

// ---------------------------------------------------------------------------
// ITU-T X.691 10.2: open-type field wrapper.
//   length determinant (octet count) + [ALIGNED: octet alignment] + payload.
// A decoder that does not know the payload type can skip exactly `length`
// octets; a declared length past the stream end raises PerError.
// ---------------------------------------------------------------------------
void writeOpenType(BitWriter& writer, Mode mode,
                   const std::vector<uint8_t>& payload);

std::vector<uint8_t> readOpenType(BitReader& reader, Mode mode);

// Reads and validates an open-type wrapper and discards its payload.
void skipOpenType(BitReader& reader, Mode mode);

}  // namespace per
