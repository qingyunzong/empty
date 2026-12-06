#ifndef METACSUM_CODEC_HPP
#define METACSUM_CODEC_HPP

#include <cstdint>

#include "metacsum/types.hpp"

namespace metacsum {

// ---------------------------------------------------------------------------
// Inode: 32-bit checksum split into a low 16-bit slot at 0x7C and a high
// 16-bit slot at 0x7E (fixed little-endian on-disk layout).
// ---------------------------------------------------------------------------

// Stamp a 128-byte inode buffer. `raw` fields other than the checksum slots
// must already be populated; i_generation is written at its fixed offset.
void inode_encode(std::uint8_t raw[INODE_SIZE],
                  const InodeInfo& info,
                  std::uint32_t seed);

// Verify against the *expected* identity. A stale on-disk generation therefore
// fails immediately even though the block itself is internally intact.
VerifyReport inode_verify(const std::uint8_t raw[INODE_SIZE],
                          std::uint32_t expected_ino,
                          std::uint32_t expected_generation,
                          std::uint32_t seed);

bool inode_decode(const std::uint8_t raw[INODE_SIZE],
                  InodeInfo& out) noexcept;

std::uint32_t inode_read_checksum(const std::uint8_t raw[INODE_SIZE]) noexcept;
void inode_write_checksum(std::uint8_t raw[INODE_SIZE],
                          std::uint32_t checksum) noexcept;

// Recycling: bump the generation and restamp. Every residual old-generation
// block (in-disk inode image, extent nodes and directory blocks keyed on the
// old generation) stops verifying.
void inode_reuse(std::uint8_t raw[INODE_SIZE],
                 InodeInfo& info,
                 std::uint32_t seed);

// ---------------------------------------------------------------------------
// Extent tree node: identity (ino, generation, logical_block).
// ---------------------------------------------------------------------------

void extent_encode(std::uint8_t block[BLOCK_SIZE],
                   std::uint32_t ino,
                   std::uint32_t generation,
                   std::uint32_t logical_block,
                   std::uint16_t depth,
                   const ExtentEntry* entries,
                   std::uint16_t entry_count,
                   std::uint32_t seed);

VerifyReport extent_verify(const std::uint8_t block[BLOCK_SIZE],
                           std::uint32_t expected_ino,
                           std::uint32_t expected_generation,
                           std::uint32_t expected_logical_block,
                           std::uint32_t seed);

// ---------------------------------------------------------------------------
// Directory block: ext4_dir_entry_tail in the final 12 bytes, identity
// (dir_ino, dir_gen).
// ---------------------------------------------------------------------------

bool directory_encode(std::uint8_t block[BLOCK_SIZE],
                      std::uint32_t dir_ino,
                      std::uint32_t dir_gen,
                      const DirEntry* entries,
                      std::size_t entry_count,
                      std::uint32_t seed);

VerifyReport directory_verify(const std::uint8_t block[BLOCK_SIZE],
                              std::uint32_t expected_dir_ino,
                              std::uint32_t expected_dir_gen,
                              std::uint32_t seed);

// ---------------------------------------------------------------------------
// Allocation bitmap blocks: identity (block_no), checksum in the last 4 bytes.
// ---------------------------------------------------------------------------

void bitmap_encode(std::uint8_t block[BLOCK_SIZE],
                   const std::uint8_t payload[BITMAP_PAYLOAD_SIZE],
                   std::uint64_t block_no,
                   std::uint32_t seed);

VerifyReport bitmap_verify(const std::uint8_t block[BLOCK_SIZE],
                           std::uint64_t expected_block_no,
                           std::uint32_t seed);

}  // namespace metacsum

#endif
