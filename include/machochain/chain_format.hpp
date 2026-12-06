#pragma once

#include <cstdint>

#include "machochain/error.hpp"

// Strict packing/unpacking for the DYLD_CHAINED_PTR_64 and
// DYLD_CHAINED_PTR_64_OFFSET 64-bit chained pointer words.
//
// Wire layout (little-endian word, identical for both pointer formats,
// matching mach-o/fixup-chains.h):
//
//   bit 63        bind discriminator (0 = rebase, 1 = bind)
//   bits 51..62   next: 12-bit link distance in units of 4 bytes
//   rebase only:
//     bits 0..35   target: 36-bit low target address
//     bits 36..43  high8:  8-bit high address byte field
//     bits 44..50  reserved: 7 zero bits
//   bind only:
//     bits 0..23   ordinal: 24-bit import ordinal
//     bits 24..31  addend:  8-bit pointer addend
//     bits 32..50  reserved: 19 zero bits
//
// For DYLD_CHAINED_PTR_64 the rebase target is a link-time VM address and
// the high8 field carries the top byte (VA bits 56..63), as encoded by the
// Apple ld64/lld writers. DYLD_CHAINED_PTR_64_OFFSET stores an image-base
// relative offset using the contiguous 44-bit composition target|high8<<36.

namespace machochain {

// Authentic dyld_chained_ptr_format identifiers from mach-o/fixup-chains.h.
enum class ChainPtrFormat : uint16_t {
    None = 0,
    Arm64E = 1,
    Ptr64 = 2,          // DYLD_CHAINED_PTR_64: target is a vmAddr
    Ptr32 = 3,
    Ptr32Cache = 4,
    Ptr32Firmware = 5,
    Ptr64Offset = 6,    // DYLD_CHAINED_PTR_64_OFFSET: target is a vm offset
};

// Page-start marker values (dyld_chained_starts_in_segment.page_start[]).
constexpr uint16_t CHAIN_START_NONE = 0xFFFFu; // page has no fixups
constexpr uint16_t CHAIN_START_MULTI = 0x8000u; // page has several chain starts
constexpr uint16_t CHAIN_START_LAST = 0x8000u;  // last entry of a chain_starts list
constexpr uint16_t CHAIN_START_INDEX_MASK = 0x7FFFu;

constexpr unsigned CHAIN64_BIND_SHIFT = 63u;
constexpr uint64_t CHAIN64_BIND_BIT = UINT64_C(1) << 63;

constexpr unsigned CHAIN64_NEXT_SHIFT = 51u;
constexpr uint64_t CHAIN64_NEXT_MASK = UINT64_C(0xFFF) << 51;
constexpr uint32_t CHAIN64_NEXT_MAX = 0xFFFu;
constexpr uint32_t CHAIN64_NEXT_STRIDE_BYTES = 4u;

constexpr unsigned CHAIN64_REBASE_TARGET_BITS = 36u;
constexpr uint64_t CHAIN64_REBASE_TARGET_MASK = (UINT64_C(1) << 36) - 1u;
constexpr unsigned CHAIN64_HIGH8_SHIFT = 36u;
constexpr uint64_t CHAIN64_HIGH8_MASK = UINT64_C(0xFF) << 36;
constexpr unsigned CHAIN64_REBASE_RESERVED_SHIFT = 44u;
constexpr uint64_t CHAIN64_REBASE_RESERVED_MASK = UINT64_C(0x7) << 44;

constexpr unsigned CHAIN64_ORDINAL_BITS = 24u;
constexpr uint32_t CHAIN64_ORDINAL_MAX = 0xFFFFFFu;
constexpr uint64_t CHAIN64_ORDINAL_MASK = (UINT64_C(1) << 24) - 1u;
constexpr unsigned CHAIN64_BIND_ADDEND_SHIFT = 24u;
constexpr uint64_t CHAIN64_BIND_ADDEND_MASK = UINT64_C(0xFF) << 24;
constexpr unsigned CHAIN64_BIND_RESERVED_SHIFT = 32u;
constexpr uint64_t CHAIN64_BIND_RESERVED_MASK = (UINT64_C(0x7FFFF) << 32);

struct Chain64RebaseFields {
    uint64_t target = 0; // 36-bit field (bits 0..35)
    uint8_t high8 = 0;   // 8-bit field (bits 36..43 of the word)
    uint16_t next = 0;   // 12-bit link distance in 4-byte units
};

struct Chain64BindFields {
    uint32_t ordinal = 0; // 24-bit import ordinal
    uint8_t addend = 0;   // 8-bit pointer addend
    uint16_t next = 0;    // 12-bit link distance in 4-byte units
};

inline bool chain64IsBind(uint64_t word) {
    return (word & CHAIN64_BIND_BIT) != 0;
}

inline Chain64RebaseFields chain64DecodeRebase(uint64_t word) {
    if (chain64IsBind(word)) {
        throw Error("chain64DecodeRebase called on a bind word");
    }
    Chain64RebaseFields fields;
    fields.target = word & CHAIN64_REBASE_TARGET_MASK;
    fields.high8 = static_cast<uint8_t>((word & CHAIN64_HIGH8_MASK) >> CHAIN64_HIGH8_SHIFT);
    fields.next = static_cast<uint16_t>((word & CHAIN64_NEXT_MASK) >> CHAIN64_NEXT_SHIFT);
    return fields;
}

inline Chain64BindFields chain64DecodeBind(uint64_t word) {
    if (!chain64IsBind(word)) {
        throw Error("chain64DecodeBind called on a rebase word");
    }
    Chain64BindFields fields;
    fields.ordinal = static_cast<uint32_t>(word & CHAIN64_ORDINAL_MASK);
    fields.addend =
        static_cast<uint8_t>((word & CHAIN64_BIND_ADDEND_MASK) >> CHAIN64_BIND_ADDEND_SHIFT);
    fields.next = static_cast<uint16_t>((word & CHAIN64_NEXT_MASK) >> CHAIN64_NEXT_SHIFT);
    return fields;
}

// Packs a rebase word. Reserved bits are forced to zero and field ranges are
// validated so a caller can never smuggle bits into the discriminator/next.
inline uint64_t chain64PackRebase(const Chain64RebaseFields& fields) {
    if (fields.target > CHAIN64_REBASE_TARGET_MASK) {
        throw Error("rebase target does not fit 36 bits");
    }
    if (fields.next > CHAIN64_NEXT_MAX) {
        throw Error("chain next does not fit 12 bits");
    }
    uint64_t word = fields.target & CHAIN64_REBASE_TARGET_MASK;
    word |= (static_cast<uint64_t>(fields.high8) << CHAIN64_HIGH8_SHIFT) & CHAIN64_HIGH8_MASK;
    word |= (static_cast<uint64_t>(fields.next) << CHAIN64_NEXT_SHIFT) & CHAIN64_NEXT_MASK;
    // bind bit stays clear; reserved bits stay zero.
    return word;
}

inline uint64_t chain64PackBind(const Chain64BindFields& fields) {
    if (fields.ordinal > CHAIN64_ORDINAL_MAX) {
        throw Error("bind ordinal does not fit 24 bits");
    }
    if (fields.next > CHAIN64_NEXT_MAX) {
        throw Error("chain next does not fit 12 bits");
    }
    uint64_t word = static_cast<uint64_t>(fields.ordinal) & CHAIN64_ORDINAL_MASK;
    word |= (static_cast<uint64_t>(fields.addend) << CHAIN64_BIND_ADDEND_SHIFT) &
            CHAIN64_BIND_ADDEND_MASK;
    word |= (static_cast<uint64_t>(fields.next) << CHAIN64_NEXT_SHIFT) & CHAIN64_NEXT_MASK;
    word |= CHAIN64_BIND_BIT;
    return word;
}

// Authentic DYLD_CHAINED_PTR_64 VM-address reconstruction: the high8 field
// stores the target's top byte (VA bits 56..63). Valid encoded VAs have
// bits 36..55 clear (the 64 GiB low-image / canonical-top-byte domain).
inline uint64_t chain64RebaseVmAddr(const Chain64RebaseFields& fields) {
    return fields.target | (static_cast<uint64_t>(fields.high8) << 56);
}

// Contiguous 44-bit composition used by DYLD_CHAINED_PTR_64_OFFSET
// image-relative offsets and by plain field-level tooling.
inline uint64_t chain64RebaseOffset44(const Chain64RebaseFields& fields) {
    return fields.target | (static_cast<uint64_t>(fields.high8) << CHAIN64_HIGH8_SHIFT);
}

// Encodes a link-time VM address into the PTR_64 field representation.
inline uint64_t chain64EncodeRebaseVmAddr(uint64_t vmAddr, uint16_t next) {
    constexpr uint64_t MIDDLE_MASK = (UINT64_C(1) << 56) - (UINT64_C(1) << 36);
    if ((vmAddr & MIDDLE_MASK) != 0) {
        throw Error("PTR_64 rebase address has unsupported bits 36..55");
    }
    Chain64RebaseFields fields;
    fields.target = vmAddr & CHAIN64_REBASE_TARGET_MASK;
    fields.high8 = static_cast<uint8_t>((vmAddr >> 56) & 0xFFu);
    fields.next = next;
    return chain64PackRebase(fields);
}

// Encodes a 44-bit image-relative offset into the PTR_64_OFFSET representation.
inline uint64_t chain64EncodeRebaseOffset(uint64_t offset44, uint16_t next) {
    if (offset44 >= (UINT64_C(1) << 44)) {
        throw Error("PTR_64_OFFSET rebase offset does not fit 44 bits");
    }
    Chain64RebaseFields fields;
    fields.target = offset44 & CHAIN64_REBASE_TARGET_MASK;
    fields.high8 = static_cast<uint8_t>((offset44 >> CHAIN64_HIGH8_SHIFT) & 0xFFu);
    fields.next = next;
    return chain64PackRebase(fields);
}

// Byte distance represented by a next field value (4-byte stride).
inline uint32_t chain64NextByteDelta(uint16_t next) {
    return static_cast<uint32_t>(next) * CHAIN64_NEXT_STRIDE_BYTES;
}

} // namespace machochain
