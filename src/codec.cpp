#include "metacsum/codec.hpp"

#include <cstring>

#include "metacsum/crc32c.hpp"
#include "metacsum/endian.hpp"

namespace metacsum {

namespace {

struct Hole {
    std::size_t offset;
    std::size_t length;
};

constexpr std::uint8_t kZeros[16] = {};

// CRC over a block while every listed checksum slot is treated as all-zero,
// matching the ext4 rule that checksum fields never feed themselves.
std::uint32_t feed_block_zeroed(std::uint32_t crc,
                                const std::uint8_t* block,
                                std::size_t total,
                                const Hole* holes,
                                std::size_t hole_count) {
    std::size_t cursor = 0;
    for (std::size_t h = 0; h < hole_count; ++h) {
        const Hole& hole = holes[h];
        crc = crc32c_feed(crc, block + cursor, hole.offset - cursor);
        crc = crc32c_feed(crc, kZeros, hole.length);
        cursor = hole.length + hole.offset;
    }
    return crc32c_feed(crc, block + cursor, total - cursor);
}

std::uint32_t feed_identity2(std::uint32_t crc,
                             std::uint32_t first,
                             std::uint32_t second) {
    crc = crc32c_feed_le32(crc, first);
    return crc32c_feed_le32(crc, second);
}

std::uint32_t feed_identity3(std::uint32_t crc,
                             std::uint32_t first,
                             std::uint32_t second,
                             std::uint32_t third) {
    crc = feed_identity2(crc, first, second);
    return crc32c_feed_le32(crc, third);
}

std::uint32_t feed_block_no(std::uint32_t crc, std::uint64_t block_no) {
    std::uint8_t bytes[8];
    for (std::size_t i = 0; i < 8; ++i) {
        bytes[i] = static_cast<std::uint8_t>(
            (block_no >> (8u * i)) & 0xFFu);
    }
    return crc32c_feed(crc, bytes, sizeof(bytes));
}

constexpr std::size_t INODE_OFF_MODE = 0x00;
constexpr std::size_t INODE_OFF_SIZE = 0x04;
constexpr std::size_t INODE_OFF_FLAGS = 0x20;
constexpr std::size_t INODE_OFF_INO = 0x28;

constexpr std::size_t EXT_ENTRY_OFF_LOGICAL = 0x00;
constexpr std::size_t EXT_ENTRY_OFF_COUNT = 0x04;
constexpr std::size_t EXT_ENTRY_OFF_START_LO = 0x08;
constexpr std::size_t EXT_ENTRY_OFF_START_HI = 0x0A;

VerifyReport make_report(VerifyCode code,
                         std::uint32_t stored,
                         std::uint32_t computed) {
    VerifyReport report;
    report.code = code;
    report.stored_crc = stored;
    report.computed_crc = computed;
    return report;
}

}  // namespace

const char* verify_code_name(VerifyCode code) noexcept {
    switch (code) {
        case VerifyCode::Ok:
            return "Ok";
        case VerifyCode::BadChecksum:
            return "BadChecksum";
        case VerifyCode::BadExtentMagic:
            return "BadExtentMagic";
        case VerifyCode::BadDirTailMagic:
            return "BadDirTailMagic";
        case VerifyCode::BadSuperblockMagic:
            return "BadSuperblockMagic";
        case VerifyCode::BadArgument:
            return "BadArgument";
    }
    return "Unknown";
}

// ---------------------------------------------------------------------------
// Inode
// ---------------------------------------------------------------------------

std::uint32_t inode_read_checksum(
        const std::uint8_t raw[INODE_SIZE]) noexcept {
    const std::uint16_t low = load_le16(raw + INODE_OFF_CHECKSUM_LO);
    const std::uint16_t high = load_le16(raw + INODE_OFF_CHECKSUM_HI);
    return static_cast<std::uint32_t>(low) |
           (static_cast<std::uint32_t>(high) << 16);
}

void inode_write_checksum(std::uint8_t raw[INODE_SIZE],
                          std::uint32_t checksum) noexcept {
    store_le16(raw + INODE_OFF_CHECKSUM_LO,
               static_cast<std::uint16_t>(checksum & 0xFFFFu));
    store_le16(raw + INODE_OFF_CHECKSUM_HI,
               static_cast<std::uint16_t>((checksum >> 16) & 0xFFFFu));
}

void inode_encode(std::uint8_t raw[INODE_SIZE],
                  const InodeInfo& info,
                  std::uint32_t seed) {
    store_le32(raw + INODE_OFF_MODE, info.mode);
    store_le32(raw + INODE_OFF_SIZE, info.size_lo);
    store_le32(raw + INODE_OFF_FLAGS, info.flags);
    store_le32(raw + INODE_OFF_INO, info.ino);
    store_le32(raw + INODE_OFF_GENERATION, info.generation);
    inode_write_checksum(raw, 0);

    const Hole holes[2] = {
        {INODE_OFF_CHECKSUM_LO, sizeof(std::uint16_t)},
        {INODE_OFF_CHECKSUM_HI, sizeof(std::uint16_t)}};
    std::uint32_t crc = feed_identity2(seed, info.ino, info.generation);
    crc = feed_block_zeroed(crc, raw, INODE_SIZE, holes, 2);
    inode_write_checksum(raw, crc);
}

VerifyReport inode_verify(const std::uint8_t raw[INODE_SIZE],
                          std::uint32_t expected_ino,
                          std::uint32_t expected_generation,
                          std::uint32_t seed) {
    const std::uint32_t stored = inode_read_checksum(raw);
    const Hole holes[2] = {
        {INODE_OFF_CHECKSUM_LO, sizeof(std::uint16_t)},
        {INODE_OFF_CHECKSUM_HI, sizeof(std::uint16_t)}};
    std::uint32_t crc =
        feed_identity2(seed, expected_ino, expected_generation);
    crc = feed_block_zeroed(crc, raw, INODE_SIZE, holes, 2);
    const VerifyCode code =
        (stored == crc) ? VerifyCode::Ok : VerifyCode::BadChecksum;
    return make_report(code, stored, crc);
}

bool inode_decode(const std::uint8_t raw[INODE_SIZE],
                  InodeInfo& out) noexcept {
    out.mode = load_le32(raw + INODE_OFF_MODE);
    out.size_lo = load_le32(raw + INODE_OFF_SIZE);
    out.flags = load_le32(raw + INODE_OFF_FLAGS);
    out.ino = load_le32(raw + INODE_OFF_INO);
    out.generation = load_le32(raw + INODE_OFF_GENERATION);
    return true;
}

void inode_reuse(std::uint8_t raw[INODE_SIZE],
                 InodeInfo& info,
                 std::uint32_t seed) {
    ++info.generation;
    inode_encode(raw, info, seed);
}

// ---------------------------------------------------------------------------
// Extent tree node
// ---------------------------------------------------------------------------

void extent_encode(std::uint8_t block[BLOCK_SIZE],
                   std::uint32_t ino,
                   std::uint32_t generation,
                   std::uint32_t logical_block,
                   std::uint16_t depth,
                   const ExtentEntry* entries,
                   std::uint16_t entry_count,
                   std::uint32_t seed) {
    std::memset(block, 0, BLOCK_SIZE);
    const std::uint16_t bounded_count =
        entry_count > static_cast<std::uint16_t>(EXT_MAX_ENTRIES)
            ? static_cast<std::uint16_t>(EXT_MAX_ENTRIES)
            : entry_count;

    store_le16(block + EXT_OFF_MAGIC,
               static_cast<std::uint16_t>(EXTENT_HEADER_MAGIC));
    store_le16(block + EXT_OFF_ENTRIES, bounded_count);
    store_le16(block + EXT_OFF_MAX,
               static_cast<std::uint16_t>(EXT_MAX_ENTRIES));
    store_le16(block + EXT_OFF_DEPTH, depth);
    store_le32(block + EXT_OFF_GENERATION, generation);
    store_le32(block + EXT_OFF_CHECKSUM, 0);

    for (std::uint16_t i = 0; i < bounded_count; ++i) {
        std::uint8_t* entry =
            block + EXT_HEADER_SIZE +
            static_cast<std::size_t>(i) * EXT_ENTRY_SIZE;
        store_le32(entry + EXT_ENTRY_OFF_LOGICAL,
                   entries[i].logical_block);
        store_le16(entry + EXT_ENTRY_OFF_COUNT, entries[i].count);
        store_le32(entry + EXT_ENTRY_OFF_START_LO,
                   static_cast<std::uint32_t>(
                       entries[i].physical_block & 0xFFFFFFFFu));
        store_le16(entry + EXT_ENTRY_OFF_START_HI,
                   static_cast<std::uint16_t>(
                       (entries[i].physical_block >> 32) & 0xFFFFu));
    }

    const Hole hole = {EXT_OFF_CHECKSUM, sizeof(std::uint32_t)};
    std::uint32_t crc =
        feed_identity3(seed, ino, generation, logical_block);
    crc = feed_block_zeroed(crc, block, BLOCK_SIZE, &hole, 1);
    store_le32(block + EXT_OFF_CHECKSUM, crc);
}

VerifyReport extent_verify(const std::uint8_t block[BLOCK_SIZE],
                           std::uint32_t expected_ino,
                           std::uint32_t expected_generation,
                           std::uint32_t expected_logical_block,
                           std::uint32_t seed) {
    if (load_le16(block + EXT_OFF_MAGIC) !=
        static_cast<std::uint16_t>(EXTENT_HEADER_MAGIC)) {
        return make_report(VerifyCode::BadExtentMagic,
                           load_le32(block + EXT_OFF_CHECKSUM), 0);
    }
    const std::uint32_t stored = load_le32(block + EXT_OFF_CHECKSUM);
    const Hole hole = {EXT_OFF_CHECKSUM, sizeof(std::uint32_t)};
    std::uint32_t crc = feed_identity3(
        seed, expected_ino, expected_generation, expected_logical_block);
    crc = feed_block_zeroed(crc, block, BLOCK_SIZE, &hole, 1);
    const VerifyCode code =
        (stored == crc) ? VerifyCode::Ok : VerifyCode::BadChecksum;
    return make_report(code, stored, crc);
}

// ---------------------------------------------------------------------------
// Directory block with ext4_dir_entry_tail
// ---------------------------------------------------------------------------

bool directory_encode(std::uint8_t block[BLOCK_SIZE],
                      std::uint32_t dir_ino,
                      std::uint32_t dir_gen,
                      const DirEntry* entries,
                      std::size_t entry_count,
                      std::uint32_t seed) {
    std::memset(block, 0, BLOCK_SIZE);
    const std::size_t tail_base = BLOCK_SIZE - DIR_TAIL_SIZE;

    std::size_t offset = 0;
    for (std::size_t i = 0; i < entry_count; ++i) {
        const std::size_t raw_len =
            sizeof(std::uint32_t) + 2u + 2u + entries[i].name_len;
        const std::size_t rec_len =
            (raw_len + 3u) & ~static_cast<std::size_t>(3u);
        if (offset + rec_len > tail_base) {
            return false;
        }
        std::uint8_t* record = block + offset;
        store_le32(record, entries[i].ino);
        store_le16(record + 0x04, static_cast<std::uint16_t>(rec_len));
        record[0x06] = entries[i].name_len;
        record[0x07] = entries[i].file_type;
        if (entries[i].name_len != 0 && entries[i].name != nullptr) {
            std::memcpy(record + 8, entries[i].name, entries[i].name_len);
        }
        offset += rec_len;
    }

    std::uint8_t* tail = block + tail_base;
    store_le32(tail + DIR_TAIL_OFF_INODE, 0);
    store_le16(tail + DIR_TAIL_OFF_REC_LEN, DIR_TAIL_REC_LEN);
    tail[DIR_TAIL_OFF_NAME_LEN] = 0;
    tail[DIR_TAIL_OFF_FILE_TYPE] = DIR_TAIL_FILE_TYPE;
    store_le32(tail + DIR_TAIL_OFF_CHECKSUM, 0);

    const Hole hole = {tail_base + DIR_TAIL_OFF_CHECKSUM,
                       sizeof(std::uint32_t)};
    std::uint32_t crc = feed_identity2(seed, dir_ino, dir_gen);
    crc = feed_block_zeroed(crc, block, BLOCK_SIZE, &hole, 1);
    store_le32(tail + DIR_TAIL_OFF_CHECKSUM, crc);
    return true;
}

VerifyReport directory_verify(const std::uint8_t block[BLOCK_SIZE],
                              std::uint32_t expected_dir_ino,
                              std::uint32_t expected_dir_gen,
                              std::uint32_t seed) {
    const std::size_t tail_base = BLOCK_SIZE - DIR_TAIL_SIZE;
    const std::uint8_t* tail = block + tail_base;
    if (load_le16(tail + DIR_TAIL_OFF_REC_LEN) != DIR_TAIL_REC_LEN ||
        tail[DIR_TAIL_OFF_FILE_TYPE] != DIR_TAIL_FILE_TYPE) {
        return make_report(VerifyCode::BadDirTailMagic,
                           load_le32(tail + DIR_TAIL_OFF_CHECKSUM), 0);
    }
    const std::uint32_t stored =
        load_le32(tail + DIR_TAIL_OFF_CHECKSUM);
    const Hole hole = {tail_base + DIR_TAIL_OFF_CHECKSUM,
                       sizeof(std::uint32_t)};
    std::uint32_t crc =
        feed_identity2(seed, expected_dir_ino, expected_dir_gen);
    crc = feed_block_zeroed(crc, block, BLOCK_SIZE, &hole, 1);
    const VerifyCode code =
        (stored == crc) ? VerifyCode::Ok : VerifyCode::BadChecksum;
    return make_report(code, stored, crc);
}

// ---------------------------------------------------------------------------
// Allocation bitmap block
// ---------------------------------------------------------------------------

void bitmap_encode(std::uint8_t block[BLOCK_SIZE],
                   const std::uint8_t payload[BITMAP_PAYLOAD_SIZE],
                   std::uint64_t block_no,
                   std::uint32_t seed) {
    std::memcpy(block, payload, BITMAP_PAYLOAD_SIZE);
    store_le32(block + BITMAP_OFF_CHECKSUM, 0);

    const Hole hole = {BITMAP_OFF_CHECKSUM, sizeof(std::uint32_t)};
    std::uint32_t crc = feed_block_no(seed, block_no);
    crc = feed_block_zeroed(crc, block, BLOCK_SIZE, &hole, 1);
    store_le32(block + BITMAP_OFF_CHECKSUM, crc);
}

VerifyReport bitmap_verify(const std::uint8_t block[BLOCK_SIZE],
                           std::uint64_t expected_block_no,
                           std::uint32_t seed) {
    const std::uint32_t stored =
        load_le32(block + BITMAP_OFF_CHECKSUM);
    const Hole hole = {BITMAP_OFF_CHECKSUM, sizeof(std::uint32_t)};
    std::uint32_t crc = feed_block_no(seed, expected_block_no);
    crc = feed_block_zeroed(crc, block, BLOCK_SIZE, &hole, 1);
    const VerifyCode code =
        (stored == crc) ? VerifyCode::Ok : VerifyCode::BadChecksum;
    return make_report(code, stored, crc);
}

}  // namespace metacsum
