#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <random>
#include <span>
#include <vector>

#include "mdverify/mdverify.hpp"

namespace mdvtest {

using Bytes = std::vector<std::uint8_t>;

inline void put_u16(Bytes& buf, std::size_t offset, std::uint16_t value) {
    buf[offset] = static_cast<std::uint8_t>(value);
    buf[offset + 1] = static_cast<std::uint8_t>(value >> 8);
}

inline void put_u32(Bytes& buf, std::size_t offset, std::uint32_t value) {
    buf[offset] = static_cast<std::uint8_t>(value);
    buf[offset + 1] = static_cast<std::uint8_t>(value >> 8);
    buf[offset + 2] = static_cast<std::uint8_t>(value >> 16);
    buf[offset + 3] = static_cast<std::uint8_t>(value >> 24);
}

inline void put_u64(Bytes& buf, std::size_t offset, std::uint64_t value) {
    put_u32(buf, offset, static_cast<std::uint32_t>(value));
    put_u32(buf, offset + 4, static_cast<std::uint32_t>(value >> 32));
}

inline void put_bytes(Bytes& buf, std::size_t offset,
                      const std::array<std::uint8_t, 16>& value) {
    for (std::size_t i = 0; i < value.size(); ++i) buf[offset + i] = value[i];
}

struct SuperblockBuilder {
    // Two 4K blocks: block 0 carries the superblock, block 1 may carry the
    // bad block log (bblog_offset = 1 in 4K units).
    Bytes buf = Bytes(mdv::kSuperblockReservedBytes * 2, 0);
    std::uint32_t max_dev = 4;
    std::uint32_t raid_disks = 2;
    std::array<std::uint8_t, 16> uuid{};

    SuperblockBuilder() {
        std::array<std::uint8_t, 16> name{};
        const char label[] = "test:array";
        for (std::size_t i = 0; i < sizeof(label) - 1; ++i) {
            name[i] = static_cast<std::uint8_t>(label[i]);
        }
        uuid.fill(0xa5);

        put_u32(buf, mdv::kSbMagic, mdv::kMdSuperblockMagic);
        put_u32(buf, mdv::kSbMajor, mdv::kMdMinorVersion2);
        put_u32(buf, mdv::kSbFeature, 0);
        put_u64(buf, mdv::kSbEvents, 100);
        put_u64(buf, mdv::kSbDataOffset, 8);
        put_u32(buf, mdv::kSbNewLevel, 0xffffffff);
        buf[mdv::kSbLayout] = 0;
        buf[mdv::kSbRaidDisksU8] = static_cast<std::uint8_t>(raid_disks);
        put_u64(buf, mdv::kSbSize, 4096);
        put_u32(buf, mdv::kSbChunksize, 512);
        put_u32(buf, mdv::kSbRaidDisks, raid_disks);
        put_u32(buf, mdv::kSbLevel, static_cast<std::uint32_t>(1));
        buf[mdv::kSbLayoutVersion] = 1;
        buf[mdv::kSbInSlot] = 0;
        put_u32(buf, mdv::kSbDevNumber, 0);
        put_u32(buf, mdv::kSbMaxDev, max_dev);
        put_u32(buf, mdv::kSbMaxDevOld, 0xffffffff);
        put_bytes(buf, mdv::kSbSetUuid, uuid);
        put_bytes(buf, mdv::kSbSetName, name);
        std::array<std::uint8_t, 16> dev_uuid{};
        dev_uuid.fill(0x11);
        put_bytes(buf, mdv::kSbDevUuid, dev_uuid);
        put_u64(buf, mdv::kSbRecoveryOffset, 0xffffffffffffffffULL);
        put_u32(buf, mdv::kSbDevNumber2, 0);
        put_u32(buf, mdv::kSbCntCorrectedRead, 0);
    }

    SuperblockBuilder& set_role(std::uint32_t slot, std::uint16_t role) {
        put_u32(buf, mdv::kSbDevRoles + slot * 8, role);
        return *this;
    }

    SuperblockBuilder& enable_badblocks(std::uint8_t offset_4k = 1) {
        const std::uint32_t features =
            mdv::kFeatureBadBlockLog;
        put_u32(buf, mdv::kSbFeature, features);
        buf[mdv::kSbBblogSize] = 1;
        buf[mdv::kSbBblogOffset] = offset_4k;
        return *this;
    }

    SuperblockBuilder& set_bad_entry(std::uint16_t index,
                                     std::uint32_t start_sector_1k,
                                     std::uint32_t length_sectors) {
        const std::size_t base =
            static_cast<std::size_t>(buf[mdv::kSbBblogOffset]) * 4096;
        const std::uint64_t packed =
            static_cast<std::uint64_t>(start_sector_1k) |
            (static_cast<std::uint64_t>(length_sectors) << 32);
        put_u64(buf, base + index * 8, packed);
        const std::uint16_t current =
            static_cast<std::uint16_t>(buf[mdv::kSbBblogNumEntries] |
                                       (buf[mdv::kSbBblogNumEntries + 1] << 8));
        put_u16(buf, mdv::kSbBblogNumEntries,
                std::max(current, static_cast<std::uint16_t>(index + 1)));
        return *this;
    }

    // Compute and embed the kernel-compatible checksum.
    SuperblockBuilder& finalize_checksum() {
        put_u32(buf, mdv::kSbMaxDev, max_dev);
        auto csum = mdv::compute_superblock_checksum(buf, max_dev);
        if (csum.ok()) put_u32(buf, mdv::kSbCsum, csum.value());
        return *this;
    }

    Bytes take() { return std::move(buf); }
};

// Build a v3 write-intent bitmap image with the given set chunk indices.
inline Bytes build_v3_bitmap(std::size_t total_chunks,
                             const std::vector<std::size_t>& set_chunks,
                             std::uint32_t chunksize = 512) {
    const std::size_t bit_bytes = (total_chunks + 7) / 8;
    Bytes buf(mdv::kBitmapSuperblockBytes + bit_bytes, 0);
    put_u32(buf, mdv::kBmMagic, mdv::kBitmapMagic);
    put_u32(buf, mdv::kBmVersion, mdv::kBitmapVersionV3 << 28);
    for (std::size_t i = 0; i < 16; ++i) buf[mdv::kBmUuid + i] = 0xa5;
    put_u64(buf, mdv::kBmEvents, 7);
    put_u64(buf, mdv::kBmSyncSize, total_chunks);
    put_u32(buf, mdv::kBmChunksize, chunksize);
    put_u16(buf, mdv::kBmState, 0);
    put_u16(buf, mdv::kBmSectorsPerBit,
            static_cast<std::uint16_t>(chunksize / 512));
    for (std::size_t index : set_chunks) {
        const std::size_t byte_pos =
            mdv::kBitmapSuperblockBytes + index / 8;
        buf[byte_pos] =
            static_cast<std::uint8_t>(buf[byte_pos] | (1u << (index % 8)));
    }
    return buf;
}

// Build a v4 bitmap: block0 superblock, block1 index root, counter blocks
// starting at block 2.
inline Bytes build_v4_bitmap(std::size_t total_chunks,
                             const std::vector<std::size_t>& set_chunks,
                             std::uint32_t chunksize = 512) {
    const std::size_t data_blocks =
        (total_chunks + mdv::kV4CountersPerBlock - 1) /
        mdv::kV4CountersPerBlock;
    Bytes buf((2 + data_blocks) * mdv::kV4BlockBytes, 0);
    put_u32(buf, mdv::kBmMagic, mdv::kBitmapMagic);
    put_u32(buf, mdv::kBmVersion, mdv::kBitmapVersionV4 << 28);
    for (std::size_t i = 0; i < 16; ++i) buf[mdv::kBmUuid + i] = 0xa5;
    put_u64(buf, mdv::kBmEvents, 9);
    put_u64(buf, mdv::kBmSyncSize, total_chunks);
    put_u32(buf, mdv::kBmChunksize, chunksize);
    put_u16(buf, mdv::kBmSectorsPerBit,
            static_cast<std::uint16_t>(chunksize / 512));
    put_u32(buf, mdv::kBmV4RootBlock, 1);
    put_u32(buf, mdv::kBmV4IndexBlocks, 1);
    put_u32(buf, mdv::kBmV4DataBlocks,
             static_cast<std::uint32_t>(data_blocks));

    for (std::size_t slot = 0; slot < data_blocks; ++slot) {
        const std::uint32_t data_block = static_cast<std::uint32_t>(2 + slot);
        put_u32(buf, mdv::kV4BlockBytes + 8 + slot * 4, data_block);
    }
    for (std::size_t chunk : set_chunks) {
        const std::size_t block = 2 + chunk / mdv::kV4CountersPerBlock;
        const std::size_t counter = chunk % mdv::kV4CountersPerBlock;
        put_u64(buf, block * mdv::kV4BlockBytes + counter * 8, 1);
    }
    return buf;
}

// Deterministic PRNG-driven byte mutator for fuzz tests.
inline Bytes fuzz_case(std::uint32_t seed, std::size_t length) {
    std::mt19937 rng(seed);
    Bytes data(length);
    std::uniform_int_distribution<std::uint16_t> byte_dist(0, 255);
    for (auto& byte : data) {
        byte = static_cast<std::uint8_t>(byte_dist(rng));
    }
    return data;
}

} // namespace mdvtest
