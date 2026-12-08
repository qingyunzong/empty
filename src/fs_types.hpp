#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <vector>

namespace su {

// ---------------------------------------------------------------------------
// On-disk geometry.  The layout intentionally resembles a small UFS-like
// block file system: a superblock, two allocation bitmaps, a fixed inode
// table and then payload blocks.  Every pointer stored on disk is a block
// number and every directory entry stores an inode number.
// ---------------------------------------------------------------------------
inline constexpr uint32_t kBlockSize = 512;
inline constexpr uint32_t kTotalBlocks = 2048;
inline constexpr uint32_t kMaxInodes = 256;
inline constexpr uint32_t kInodeSize = 64;
inline constexpr uint32_t kInodesPerBlock = kBlockSize / kInodeSize; // 8
inline constexpr uint32_t kDirectBlocks = 10;
inline constexpr uint32_t kDirEntrySize = 32;
inline constexpr uint32_t kEntriesPerBlock = kBlockSize / kDirEntrySize; // 16
inline constexpr uint32_t kNameMax = 27;

inline constexpr uint32_t kSuperBlock = 0;
inline constexpr uint32_t kInodeBitmapBlock = 1;
inline constexpr uint32_t kBlockBitmapBlock = 2;
inline constexpr uint32_t kInodeTableStart = 3;
inline constexpr uint32_t kInodeTableBlocks = kMaxInodes / kInodesPerBlock; // 32
inline constexpr uint32_t kMetaBlockEnd = kInodeTableStart + kInodeTableBlocks; // 35
inline constexpr uint32_t kRootDirBlock = 35;
inline constexpr uint32_t kDir1Block = 36;
inline constexpr uint32_t kDir2Block = 37;
inline constexpr uint32_t kPayloadBlockStart = 38;

inline constexpr uint32_t kRootInode = 0;
inline constexpr uint32_t kDir1Inode = 1;
inline constexpr uint32_t kDir2Inode = 2;
inline constexpr uint32_t kFirstFreeInode = 3;

inline constexpr uint32_t kNoBlock = 0xFFFFFFFFu;
inline constexpr uint32_t kEmptyInode = 0xFFFFFFFFu;

enum class InodeMode : uint32_t {
  Free = 0,
  File = 1,
  Directory = 2,
};

// Inodes are serialised into exactly 64 bytes:
//   [0..3] mode, [4..7] nlink, [8..15] size, [16..55] direct[10].
struct DiskInode {
  uint32_t mode{static_cast<uint32_t>(InodeMode::Free)};
  uint32_t nlink{0};
  uint64_t size{0};
  std::array<uint32_t, kDirectBlocks> direct{};

  DiskInode() { direct.fill(kNoBlock); }
};

struct DiskDirEntry {
  uint32_t inode{kEmptyInode};
  std::string name;
};

inline uint32_t inodeBlock(uint32_t inode) {
  return kInodeTableStart + inode / kInodesPerBlock;
}

inline uint32_t inodeOffset(uint32_t inode) {
  return (inode % kInodesPerBlock) * kInodeSize;
}

inline uint32_t dirEntryOffset(uint32_t slot) {
  return slot * kDirEntrySize;
}

inline uint32_t bitByteIndex(uint32_t bit) { return bit / 8; }
inline uint8_t bitMask(uint32_t bit) {
  return static_cast<uint8_t>(1u << (bit % 8));
}

inline void putU32(std::vector<uint8_t>& out, uint32_t off, uint32_t value) {
  out.at(off + 0) = static_cast<uint8_t>(value & 0xFFu);
  out.at(off + 1) = static_cast<uint8_t>((value >> 8) & 0xFFu);
  out.at(off + 2) = static_cast<uint8_t>((value >> 16) & 0xFFu);
  out.at(off + 3) = static_cast<uint8_t>((value >> 24) & 0xFFu);
}

inline uint32_t getU32(const uint8_t* p, uint32_t off) {
  return static_cast<uint32_t>(p[off + 0]) |
         (static_cast<uint32_t>(p[off + 1]) << 8) |
         (static_cast<uint32_t>(p[off + 2]) << 16) |
         (static_cast<uint32_t>(p[off + 3]) << 24);
}

inline void putU64(std::vector<uint8_t>& out, uint32_t off, uint64_t value) {
  for (uint32_t i = 0; i < 8; ++i) {
    out.at(off + i) = static_cast<uint8_t>((value >> (8 * i)) & 0xFFu);
  }
}

inline uint64_t getU64(const uint8_t* p, uint32_t off) {
  uint64_t value = 0;
  for (uint32_t i = 0; i < 8; ++i) {
    value |= (static_cast<uint64_t>(p[off + i]) << (8 * i));
  }
  return value;
}

inline std::vector<uint8_t> encodeInode(const DiskInode& inode) {
  std::vector<uint8_t> out(kInodeSize, 0);
  putU32(out, 0, inode.mode);
  putU32(out, 4, inode.nlink);
  putU64(out, 8, inode.size);
  for (uint32_t i = 0; i < kDirectBlocks; ++i) {
    putU32(out, 16 + 4 * i, inode.direct[i]);
  }
  return out;
}

inline DiskInode decodeInode(const uint8_t* p) {
  DiskInode inode;
  inode.mode = getU32(p, 0);
  inode.nlink = getU32(p, 4);
  inode.size = getU64(p, 8);
  for (uint32_t i = 0; i < kDirectBlocks; ++i) {
    inode.direct[i] = getU32(p, 16 + 4 * i);
  }
  return inode;
}

inline std::vector<uint8_t> encodeDirEntry(const DiskDirEntry& entry) {
  std::vector<uint8_t> out(kDirEntrySize, 0);
  putU32(out, 0, entry.inode);
  const uint32_t len = static_cast<uint32_t>(entry.name.size());
  out.at(4) = static_cast<uint8_t>(len & 0xFFu);
  for (uint32_t i = 0; i < len && i < kNameMax; ++i) {
    out.at(5 + i) = static_cast<uint8_t>(entry.name[i]);
  }
  return out;
}

inline DiskDirEntry decodeDirEntry(const uint8_t* p) {
  DiskDirEntry entry;
  entry.inode = getU32(p, 0);
  const uint32_t len = std::min<uint32_t>(p[4], kNameMax);
  entry.name.assign(reinterpret_cast<const char*>(p + 5), len);
  return entry;
}

inline bool bitGet(const std::vector<uint8_t>& bytes, uint32_t bit) {
  return (bytes.at(bitByteIndex(bit)) & bitMask(bit)) != 0;
}

inline void bitAssign(std::vector<uint8_t>& bytes, uint32_t bit, bool value) {
  const uint8_t mask = bitMask(bit);
  if (value) {
    bytes.at(bitByteIndex(bit)) =
        static_cast<uint8_t>(bytes.at(bitByteIndex(bit)) | mask);
  } else {
    bytes.at(bitByteIndex(bit)) =
        static_cast<uint8_t>(bytes.at(bitByteIndex(bit)) & ~mask);
  }
}

inline std::vector<uint8_t> oneByte(uint8_t value) {
  return std::vector<uint8_t>{value};
}

inline std::vector<uint8_t> u32Bytes(uint32_t value) {
  std::vector<uint8_t> out(4, 0);
  putU32(out, 0, value);
  return out;
}

inline std::string trimName(const std::string& name) {
  if (name.size() > kNameMax) {
    throw std::length_error("directory name too long");
  }
  return name;
}

}  // namespace su
