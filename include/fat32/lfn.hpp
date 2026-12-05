// SPDX-License-Identifier: MIT
//
// FAT32 / VFAT Long File Name (LFN) codec and 8.3 short-name generation.
// C++17, standard library only.
#pragma once

#include <array>
#include <cstdint>
#include <string>
#include <vector>

namespace fat32::lfn {

constexpr uint8_t ATTR_LONG_NAME = 0x0F;
constexpr uint8_t LFN_SEQ_LAST = 0x40;  // bit set on the highest-sequence slot
constexpr uint8_t SLOT_DELETED = 0xE5;  // first byte of a deleted directory slot
constexpr uint8_t ATTR_DIRECTORY = 0x10;
constexpr uint8_t ATTR_ARCHIVE = 0x20;

using SlotBytes = std::array<uint8_t, 32>;

// 8-bit rotate-right累加 checksum over the 11-byte 8.3 short name field
// (8 name bytes + 3 extension bytes, space padded).
uint8_t shortNameChecksum(const uint8_t name11[11]);
uint8_t shortNameChecksum(const std::array<uint8_t, 11>& name11);

// UTF-8 <-> UTF-16 code-unit conversion (surrogate pairs preserved).
std::u16string utf8ToUtf16(const std::string& utf8);
std::string utf16ToUtf8(const std::u16string& utf16);

// Pack a formatted "BASE.EXT" short name into the 11 on-disk bytes
// (BASE padded with spaces to 8, EXT padded to 3).
std::array<uint8_t, 11> packShortField(const std::string& shortName);

struct ShortNameResult {
    std::string shortName;             // formatted uppercase "BASE.EXT"
    std::array<uint8_t, 11> field{};   // packed 8+3 bytes
};

// Generate a non-colliding 8.3 alias for a long (UTF-16) name inside a
// directory that already contains `existingShortNames` (formatted uppercase
// "BASE.EXT" strings). Implements the VFAT tilde numeric tail rules
// (PREFIX~1, PREFIX~2, ...) with correct prefix truncation.
ShortNameResult generateShortName(const std::u16string& longName,
                                  const std::vector<std::string>& existingShortNames);

// Encode a long name into physical LFN slots in ON-DISK order: the first
// returned slot carries sequence 0x40|N (farthest from the short entry)
// and the last returned slot carries sequence 1 (immediately before it).
// Every slot stores `checksum` of the paired short name.
std::vector<SlotBytes> encodeLongName(const std::u16string& name, uint8_t checksum);

// Extract the 13 UTF-16LE code units stored in one LFN slot's character
// regions (offsets 1..10, 14..25, 26..29).
std::array<uint16_t, 13> extractSlotChars(const SlotBytes& slot);

// Decode a run of raw LFN slots collected in physical on-disk order.
// Validates sequence numbering (1..N with 0x40 on the max) and, when
// `checksum` is non-null, verifies the per-slot checksum byte.
// Returns false for structurally malformed runs. On success `out` receives
// the decoded name with the terminating NUL / 0xFFFF padding removed.
bool decodePhysicalSlots(const std::vector<SlotBytes>& physicalSlots,
                         uint8_t expectedChecksum,
                         std::u16string& out,
                         bool* checksumOk = nullptr);

// Format an 11-byte short field as "NAME.EXT" (trailing spaces trimmed).
std::string formatShortField(const uint8_t field11[11]);

}  // namespace fat32::lfn
