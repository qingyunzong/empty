#ifndef METACSUM_TYPES_HPP
#define METACSUM_TYPES_HPP

#include <cstddef>
#include <cstdint>

namespace metacsum {

constexpr std::size_t BLOCK_SIZE = 4096;
constexpr std::size_t UUID_SIZE = 16;
constexpr std::size_t INODE_SIZE = 128;
constexpr std::size_t DIR_TAIL_SIZE = 12;

constexpr std::uint32_t EXTENT_HEADER_MAGIC = 0xF30Au;
constexpr std::uint16_t DIR_TAIL_REC_LEN = 12;
constexpr std::uint8_t DIR_TAIL_FILE_TYPE = 0xDEu;
constexpr std::uint32_t SUPERBLOCK_MAGIC = 0x53454544u;  // "SEED"

// Fixed little-endian on-disk inode offsets (ext4-inspired).
constexpr std::size_t INODE_OFF_GENERATION = 0x64;
constexpr std::size_t INODE_OFF_CHECKSUM_LO = 0x7C;
constexpr std::size_t INODE_OFF_CHECKSUM_HI = 0x7E;

// Extent tree block header (fixed little-endian layout).
constexpr std::size_t EXT_OFF_MAGIC = 0x00;
constexpr std::size_t EXT_OFF_ENTRIES = 0x02;
constexpr std::size_t EXT_OFF_MAX = 0x04;
constexpr std::size_t EXT_OFF_DEPTH = 0x06;
constexpr std::size_t EXT_OFF_GENERATION = 0x08;
constexpr std::size_t EXT_OFF_CHECKSUM = 0x0C;
constexpr std::size_t EXT_HEADER_SIZE = 0x10;
constexpr std::size_t EXT_ENTRY_SIZE = 12;
constexpr std::size_t EXT_MAX_ENTRIES =
    (BLOCK_SIZE - EXT_HEADER_SIZE) / EXT_ENTRY_SIZE;

// ext4_dir_entry_tail at the final 12 bytes of a directory block.
constexpr std::size_t DIR_TAIL_OFF_INODE = 0x00;
constexpr std::size_t DIR_TAIL_OFF_REC_LEN = 0x04;
constexpr std::size_t DIR_TAIL_OFF_NAME_LEN = 0x06;
constexpr std::size_t DIR_TAIL_OFF_FILE_TYPE = 0x07;
constexpr std::size_t DIR_TAIL_OFF_CHECKSUM = 0x08;

// Bitmap blocks keep their checksum in the final four bytes.
constexpr std::size_t BITMAP_PAYLOAD_SIZE = BLOCK_SIZE - 4;
constexpr std::size_t BITMAP_OFF_CHECKSUM = BITMAP_PAYLOAD_SIZE;

enum class VerifyCode {
    Ok = 0,
    BadChecksum,
    BadExtentMagic,
    BadDirTailMagic,
    BadSuperblockMagic,
    BadArgument
};

struct VerifyReport {
    VerifyCode code = VerifyCode::Ok;
    std::uint32_t stored_crc = 0;
    std::uint32_t computed_crc = 0;

    constexpr bool ok() const noexcept {
        return code == VerifyCode::Ok;
    }
    constexpr explicit operator bool() const noexcept {
        return ok();
    }
};

// In-memory inode image handled by the codec layer.
struct InodeInfo {
    std::uint32_t ino = 0;
    std::uint32_t generation = 0;
    std::uint32_t mode = 0;
    std::uint32_t size_lo = 0;
    std::uint32_t flags = 0;
};

struct ExtentEntry {
    std::uint32_t logical_block = 0;
    std::uint16_t count = 0;
    std::uint64_t physical_block = 0;
};

struct DirEntry {
    std::uint32_t ino = 0;
    std::uint8_t file_type = 0;
    const std::uint8_t* name = nullptr;
    std::uint8_t name_len = 0;
};

const char* verify_code_name(VerifyCode code) noexcept;

}  // namespace metacsum

#endif
