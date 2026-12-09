#pragma once

#include <bit>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

#include "mdverify/endian.hpp"
#include "mdverify/types.hpp"

namespace mdv {

// Parsed write-intent bitmap ("bitm", magic 0x6d746962). Major on-disk
// versions 3 (raw packed bits after the 4K superblock) and 4 (4K index +
// counter blocks) are supported; legacy cluster layouts are rejected.
struct BitmapInfo {
    std::uint32_t magic{0};
    std::uint32_t version{0};           // on-disk major version word
    std::uint64_t events{0};
    std::array<std::uint8_t, 16> uuid{};
    std::uint64_t sync_size_sectors{0}; // chunks covered
    std::uint32_t chunksize_bytes{0};
    std::uint32_t daemon_sleep{0};
    std::uint32_t write_behind{0};
    std::uint16_t state_flags{0};
    std::uint16_t sectors_per_bit{0};

    // v4 bookkeeping (zero for v3).
    std::uint32_t root_block{0};
    std::uint32_t used_index_blocks{0};
    std::uint32_t used_data_blocks{0};
    std::uint32_t dirty_counters{0};

    std::size_t total_bits{0};
    std::size_t set_bits{0};
    std::vector<std::size_t> set_indices; // populated when collect_indices
    std::vector<Issue> issues;
};

struct BitmapParseOptions {
    // Collect every set chunk index, not only the population count. Leave
    // disabled on huge bitmaps to bound memory.
    bool collect_indices = true;
    // Hard cap on chunks the parser will walk, regardless of sync_size.
    std::size_t max_bits = 1u << 28; // 256 Mi chunks
    // Expected array UUID (first 16 bytes of sb->set_uuid style); empty skips.
    std::span<const std::uint8_t> expected_uuid{};
};

// Bitmap superblock field offsets (kernel struct mdp_superblock_s, 4K block).
inline constexpr std::size_t kBmMagic = 0;
inline constexpr std::size_t kBmVersion = 4;
inline constexpr std::size_t kBmUuid = 8;
inline constexpr std::size_t kBmEvents = 24;
inline constexpr std::size_t kBmSyncSize = 32;
inline constexpr std::size_t kBmChunksize = 40;
inline constexpr std::size_t kBmDaemonSleep = 44;
inline constexpr std::size_t kBmWriteBehind = 48;
inline constexpr std::size_t kBmState = 52;
inline constexpr std::size_t kBmSectorsPerBit = 54;
inline constexpr std::size_t kBmV4RootBlock = 56;
inline constexpr std::size_t kBmV4IndexBlocks = 60;
inline constexpr std::size_t kBmV4DataBlocks = 64;
inline constexpr std::size_t kBmV4DirtyCounters = 68;

namespace detail {

inline bool is_power_of_two(std::uint32_t value) noexcept {
    return value != 0 && (value & (value - 1)) == 0;
}

// Walk packed little-endian bitmap bytes. Bit i of the bitmap is bit (i % 8)
// of byte (i / 8); the kernel stores LSB first. Scanning works on 64-bit words
// with std::popcount so a 10k-chunk bitmap costs well under a millisecond.
inline void scan_packed_bits(ByteView bits, std::size_t total_bits,
                             bool collect, BitmapInfo& out) {
    ByteReader reader(bits);
    const std::size_t whole_words = total_bits / 64;

    // Fast path: full 64-bit words fully inside [0, total_bits).
    for (std::size_t word_index = 0; word_index < whole_words; ++word_index) {
        std::uint64_t word = 0;
        if (!reader.read_u64(word_index * sizeof(std::uint64_t), word)) return;
        if (word == 0) continue;
        out.set_bits += static_cast<std::size_t>(std::popcount(word));
        if (collect) {
            while (word != 0) {
                const int bit = std::countr_zero(word);
                out.set_indices.push_back(
                    word_index * 64 + static_cast<std::size_t>(bit));
                word &= word - 1;
            }
        }
    }

    // Remaining bits (< 64) are handled byte by byte so bits beyond
    // total_bits are neither counted nor collected; any stray set bit there
    // is reported as malformed metadata.
    const std::size_t tail_base = whole_words * 64;
    for (std::size_t index = tail_base; index < tail_base + 64; ++index) {
        const std::size_t byte_pos = index / 8;
        if (byte_pos >= bits.size()) return;
        const std::uint8_t byte = bits[byte_pos];
        const bool is_set =
            (byte & (std::uint8_t{1} << (index % 8))) != 0;
        if (index >= total_bits) {
            if (is_set) {
                out.issues.emplace_back(
                    Severity::Error, MetaError::BadRange,
                    "bitmap has set bits beyond sync_size");
            }
            continue;
        }
        if (is_set) {
            ++out.set_bits;
            if (collect) out.set_indices.push_back(index);
        }
    }
}

} // namespace detail

inline Result<BitmapInfo>
parse_bitmap(ByteView image, const BitmapParseOptions& options = {}) {
    if (image.size() < kBitmapSuperblockBytes) {
        return Result<BitmapInfo>::fail(
            MetaError::Truncated,
            "bitmap image smaller than the 4096-byte bitmap superblock");
    }
    ByteReader reader(image);
    BitmapInfo bm;

    if (!reader.read_u32(kBmMagic, bm.magic) ||
        bm.magic != kBitmapMagic) {
        return Result<BitmapInfo>::fail(
            MetaError::BadMagic, "bitmap magic 0x6d746962 (\"bitm\") not found");
    }

    reader.read_u32(kBmVersion, bm.version);
    const std::uint32_t major = bm.version >> 28;
    const std::uint32_t minor = bm.version & 0x0fffffff;
    (void)minor;
    if (major != kBitmapVersionV3 && major != kBitmapVersionV4) {
        return Result<BitmapInfo>::fail(
            MetaError::UnsupportedVersion,
            "only bitmap major versions 3 and 4 are supported");
    }

    std::span<const std::uint8_t> uuid_bytes;
    if (reader.read_bytes(kBmUuid, 16, uuid_bytes)) {
        for (std::size_t i = 0; i < 16; ++i) bm.uuid[i] = uuid_bytes[i];
    }
    reader.read_u64(kBmEvents, bm.events);
    reader.read_u64(kBmSyncSize, bm.sync_size_sectors);
    reader.read_u32(kBmChunksize, bm.chunksize_bytes);
    reader.read_u32(kBmDaemonSleep, bm.daemon_sleep);
    reader.read_u32(kBmWriteBehind, bm.write_behind);
    reader.read_u16(kBmState, bm.state_flags);
    reader.read_u16(kBmSectorsPerBit, bm.sectors_per_bit);

    if ((bm.state_flags & ~kBitmapStateMask) != 0) {
        bm.issues.emplace_back(Severity::Warning,
                               MetaError::UnsupportedFeature,
                               "unknown bitmap state flags");
    }
    if (!detail::is_power_of_two(bm.chunksize_bytes) ||
        bm.chunksize_bytes < 512) {
        bm.issues.emplace_back(Severity::Error, MetaError::BadRange,
                               "bitmap chunksize must be a power of two >= 512");
    }
    if (bm.sectors_per_bit != 0 &&
        bm.sectors_per_bit !=
            static_cast<std::uint16_t>(bm.chunksize_bytes / 512)) {
        bm.issues.emplace_back(Severity::Error, MetaError::BadRange,
                               "sectors_per_bit disagrees with chunksize");
    }
    if (!options.expected_uuid.empty()) {
        const std::size_t compare =
            std::min(options.expected_uuid.size(), std::size_t{16});
        bool mismatch = false;
        for (std::size_t i = 0; i < compare; ++i) {
            if (options.expected_uuid[i] != bm.uuid[i]) mismatch = true;
        }
        if (mismatch) {
            bm.issues.emplace_back(Severity::Error, MetaError::BadMagic,
                                   "bitmap UUID does not match the array UUID");
        }
    }

    if (bm.sync_size_sectors > options.max_bits) {
        bm.issues.emplace_back(
            Severity::Error, MetaError::AllocationLimit,
            "bitmap sync_size exceeds the configured scan cap");
    }
    const std::uint64_t capped_bits64 =
        std::min(bm.sync_size_sectors,
                 static_cast<std::uint64_t>(options.max_bits));
    if (capped_bits64 > static_cast<std::uint64_t>(SIZE_MAX)) {
        return Result<BitmapInfo>::fail(MetaError::Overflow,
                                        "bitmap bit count overflows size_t");
    }
    bm.total_bits = static_cast<std::size_t>(capped_bits64);

    if (major == kBitmapVersionV3) {
        // v3: packed bits begin immediately after the 4K superblock block.
        if (bm.total_bits == 0) {
            return Result<BitmapInfo>::ok(std::move(bm));
        }
        const std::uint64_t need64 =
            (static_cast<std::uint64_t>(bm.total_bits) + 7) / 8;
        const std::uint64_t available64 =
            image.size() - kBitmapSuperblockBytes;
        if (need64 > available64) {
            bm.issues.emplace_back(
                Severity::Error, MetaError::Truncated,
                "v3 bitmap bit storage is truncated relative to sync_size");
        }
        const std::size_t walk_bytes = static_cast<std::size_t>(
            std::min(need64, available64));
        ByteView bit_bytes =
            image.subspan(kBitmapSuperblockBytes, walk_bytes);
        detail::scan_packed_bits(bit_bytes, bm.total_bits,
                                 options.collect_indices, bm);
        return Result<BitmapInfo>::ok(std::move(bm));
    }

    // v4: block 0 holds this superblock; block 1 is the index root holding
    // up to 1023 LE u32 block pointers, then counter blocks of 512 u64s.
    reader.read_u32(kBmV4RootBlock, bm.root_block);
    reader.read_u32(kBmV4IndexBlocks, bm.used_index_blocks);
    reader.read_u32(kBmV4DataBlocks, bm.used_data_blocks);
    reader.read_u32(kBmV4DirtyCounters, bm.dirty_counters);

    if (bm.root_block != 1) {
        bm.issues.emplace_back(Severity::Error, MetaError::BadRange,
                               "v4 bitmap root index block must be block 1");
    }
    if (bm.used_index_blocks > 1) {
        bm.issues.emplace_back(
            Severity::Warning, MetaError::UnsupportedVersion,
            "multi-level v4 index trees are reported but not walked");
    }
    const std::uint64_t needed_data_blocks64 =
        (static_cast<std::uint64_t>(bm.total_bits) +
         kV4CountersPerBlock - 1) /
        kV4CountersPerBlock;
    if (needed_data_blocks64 > kV4IndexPointers) {
        bm.issues.emplace_back(
            Severity::Error, MetaError::AllocationLimit,
            "v4 bitmap exceeds the single-level index pointer capacity");
    }

    const std::size_t index_offset = kV4BlockBytes;
    std::uint64_t seen_data_blocks = 0;
    std::vector<std::uint32_t> seen_pointers;
    seen_pointers.reserve(
        static_cast<std::size_t>(std::min<std::uint64_t>(
            needed_data_blocks64, kV4IndexPointers)));

    for (std::uint64_t pointer_slot = 0;
         pointer_slot < kV4IndexPointers &&
         pointer_slot < needed_data_blocks64;
         ++pointer_slot) {
        std::uint32_t pointer = 0;
        const std::size_t pointer_pos =
            index_offset + 8 +
            static_cast<std::size_t>(pointer_slot) * sizeof(std::uint32_t);
        if (!reader.read_u32(pointer_pos, pointer)) {
            bm.issues.emplace_back(Severity::Error, MetaError::Truncated,
                                   "v4 index pointer extends past the image");
            break;
        }
        if (pointer == kV4PointerNull) break;
        if (pointer == kV4PointerBlock || pointer <= 1) {
            bm.issues.emplace_back(
                Severity::Error, MetaError::BadRange,
                "v4 index pointer references a non-data block");
            continue;
        }
        const std::uint64_t block_end64 =
            (static_cast<std::uint64_t>(pointer) + 1) * kV4BlockBytes;
        if (block_end64 > image.size()) {
            bm.issues.emplace_back(
                Severity::Error, MetaError::IndexOutOfBounds,
                "v4 data block pointer escapes the bitmap image");
            continue;
        }
        // Cycle / alias detection: two index slots must not claim one block.
        bool aliased = false;
        for (const std::uint32_t earlier : seen_pointers) {
            if (earlier == pointer) {
                aliased = true;
                break;
            }
        }
        if (aliased) {
            bm.issues.emplace_back(
                Severity::Error, MetaError::OverlapConflict,
                "v4 index contains duplicate/aliased data block pointers");
            continue;
        }
        seen_pointers.push_back(pointer);
        ++seen_data_blocks;

        // Counter blocks hold 512 LE u64 counters; counter != 0 means the
        // corresponding chunk is marked in the write-intent bitmap.
        const std::size_t block_offset =
            static_cast<std::size_t>(pointer) * kV4BlockBytes;
        const std::size_t base_bit =
            static_cast<std::size_t>(pointer_slot) * kV4CountersPerBlock;
        for (std::uint32_t counter_index = 0;
             counter_index < kV4CountersPerBlock; ++counter_index) {
            const std::size_t bit_index = base_bit + counter_index;
            if (bit_index >= bm.total_bits) break;
            std::uint64_t counter = 0;
            if (!reader.read_u64(
                    block_offset + counter_index * sizeof(std::uint64_t),
                    counter)) {
                bm.issues.emplace_back(
                    Severity::Error, MetaError::Truncated,
                    "v4 counter extends past the bitmap image");
                break;
            }
            if (counter != 0) {
                ++bm.set_bits;
                if (options.collect_indices) {
                    bm.set_indices.push_back(bit_index);
                }
            }
        }
    }

    if (bm.used_data_blocks != 0 &&
        bm.used_data_blocks != seen_data_blocks) {
        bm.issues.emplace_back(
            Severity::Warning, MetaError::BadRange,
            "v4 used_data_blocks disagrees with reachable pointer blocks");
    }
    return Result<BitmapInfo>::ok(std::move(bm));
}

} // namespace mdv
