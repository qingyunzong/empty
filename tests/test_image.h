#pragma once

#include <algorithm>
#include <cstring>
#include <limits>
#include <random>
#include <span>
#include <system_error>
#include <vector>

#include "f2fs_readonly/parser.h"
#include "f2fs_readonly/reader.h"

namespace f2fsro_test {

constexpr uint32_t BLOCK_SIZE = 4096u;
constexpr uint32_t CP_BASE = 2u;
constexpr uint32_t CP_SLOT_STRIDE = 1024u;
constexpr uint32_t CP_CRC_OFF = 1196u;
constexpr uint32_t CP_MAGIC_OFF = 1200u;
constexpr uint32_t CP_MAGIC = 0x1c141644u;
constexpr uint32_t SB_OFF = 768u;
constexpr uint32_t NAT_JOURNAL_ENTRIES = 908u;
constexpr uint32_t NAT_PER_BLOCK = 455u;
constexpr uint32_t SIT_PER_BLOCK = 34u;

inline void put16(std::byte* p, uint16_t v) {
    p[0] = static_cast<std::byte>(v & 0xffu);
    p[1] = static_cast<std::byte>((v >> 8) & 0xffu);
}

inline void put32(std::byte* p, uint32_t v) {
    p[0] = static_cast<std::byte>(v & 0xffu);
    p[1] = static_cast<std::byte>((v >> 8) & 0xffu);
    p[2] = static_cast<std::byte>((v >> 16) & 0xffu);
    p[3] = static_cast<std::byte>((v >> 24) & 0xffu);
}

inline void put64(std::byte* p, uint64_t v) {
    put32(p, static_cast<uint32_t>(v));
    put32(p + 4, static_cast<uint32_t>(v >> 32));
}

inline void put24(uint8_t* p, uint32_t v) {
    p[0] = static_cast<uint8_t>(v);
    p[1] = static_cast<uint8_t>(v >> 8);
    p[2] = static_cast<uint8_t>(v >> 16);
}

inline uint32_t get32(const std::byte* p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

inline uint32_t crc32(const std::byte* data, size_t size) {
    uint32_t crc = 0xffffffffu;
    for (size_t i = 0; i < size; ++i) {
        crc ^= static_cast<uint8_t>(data[i]);
        for (int bit = 0; bit < 8; ++bit) {
            const uint32_t mask = (crc & 1u) ? 0xedb88320u : 0u;
            crc = (crc >> 1) ^ mask;
        }
    }
    return crc ^ 0xffffffffu;
}

struct Geometry {
    uint32_t total_blocks = 0;
    uint32_t blocks_per_segment = 512;
    uint32_t main_segments = 2;
    uint32_t nid_count = 600;

    uint32_t sit_blocks() const {
        return (main_segments + SIT_PER_BLOCK - 1u) / SIT_PER_BLOCK;
    }
    uint32_t nat_blocks() const {
        return (nid_count + NAT_PER_BLOCK - 1u) / NAT_PER_BLOCK;
    }
    uint32_t cp_pack_start() const { return CP_BASE; }
    uint32_t sit_pack_start() const { return CP_BASE + 2u * CP_SLOT_STRIDE; }
    uint32_t nat_pack_start() const { return sit_pack_start() + sit_blocks(); }
    uint32_t ssa_pack_start() const { return nat_pack_start() + nat_blocks(); }
    uint32_t main_pack_start() const {
        return ssa_pack_start() + main_segments;
    }
};

struct ImageOptions {
    uint64_t first_version = 10;
    uint64_t second_version = 11;
    bool first_valid = true;
    bool second_valid = true;
    uint32_t nid_count_override = 0;
    uint32_t main_segments_override = 0;
    bool valid_nat = true;
};

class VectorReader final : public f2fsro::RandomReader {
public:
    explicit VectorReader(std::vector<std::byte> image)
        : image_(std::move(image)) {}

    std::error_code read(uint64_t offset,
                         std::span<std::byte> dst) override {
        if (offset > image_.size() || dst.size() > image_.size() - offset) {
            return std::make_error_code(std::errc::no_message_available);
        }
        std::memcpy(dst.data(), image_.data() + offset, dst.size());
        return {};
    }

    uint64_t size() const noexcept override { return image_.size(); }

    std::vector<std::byte>& bytes() noexcept { return image_; }
    const std::vector<std::byte>& bytes() const noexcept { return image_; }

private:
    std::vector<std::byte> image_;
};

inline void write_superblock(std::vector<std::byte>& image,
                              const Geometry& geometry) {
    auto sb = [&](uint32_t block) {
        std::byte* p = image.data() + block * BLOCK_SIZE + SB_OFF;
        put32(p + 0, f2fsro::F2FS_SUPER_MAGIC);
        put32(p + 4, 1);
        put32(p + 8, 10);
        put32(p + 12, 9);
        put32(p + 16, 3);
        put32(p + 20, 12);
        put32(p + 24, 9);
        put32(p + 28, 1);
        put32(p + 32, geometry.total_blocks / geometry.blocks_per_segment);
        put32(p + 36, 0);
        put32(p + 40, geometry.nid_count);
        put32(p + 44, geometry.nid_count);
        put32(p + 48, geometry.total_blocks);
        put32(p + 52, 3);
        put32(p + 56, geometry.nid_count);
        put32(p + 68, 2);
        put32(p + 80, geometry.cp_pack_start());
        put32(p + 84, geometry.cp_pack_start());
        put32(p + 88, geometry.sit_pack_start());
        put32(p + 92, geometry.nat_pack_start());
        put32(p + 96, geometry.ssa_pack_start());
        put32(p + 100, geometry.main_pack_start());
    };
    sb(0);
    sb(1);
}

inline void write_checkpoint(std::vector<std::byte>& image,
                             const Geometry& geometry, uint32_t slot,
                             uint64_t version, bool valid) {
    const uint32_t first = CP_BASE + slot * CP_SLOT_STRIDE;
    std::byte* cp = image.data() + first * BLOCK_SIZE;
    std::memset(cp, 0, BLOCK_SIZE * 3u);
    put64(cp + 0, version);
    std::byte* second = cp + BLOCK_SIZE;
    put32(second + 256, 1);
    put32(second + 260, geometry.sit_pack_start());
    put32(second + 264, geometry.sit_blocks());
    put32(second + 268, geometry.nat_pack_start());
    put32(second + 272, geometry.nat_blocks());
    put32(second + 276, geometry.ssa_pack_start());
    put32(second + 280, geometry.main_segments);
    put32(second + 284, geometry.main_pack_start());
    put32(cp + BLOCK_SIZE + CP_MAGIC_OFF, CP_MAGIC);
    put32(cp + BLOCK_SIZE + CP_CRC_OFF, 0);
    const uint32_t crc = valid
        ? crc32(cp + BLOCK_SIZE, BLOCK_SIZE)
        : crc32(cp + BLOCK_SIZE, BLOCK_SIZE) ^ 0x12345678u;
    put32(cp + BLOCK_SIZE + CP_CRC_OFF, crc);
}

inline void write_nat_journal(std::vector<std::byte>& image,
                              uint32_t slot, uint32_t main_base) {
    std::byte* journal =
        image.data() + (CP_BASE + slot * CP_SLOT_STRIDE + 2u) * BLOCK_SIZE;
    put16(journal, 2);
    put16(journal + 2, 0);
    put32(journal + 4, 3);
    put32(journal + 8, 4);
    const uint32_t addresses_offset = 4u +
        NAT_JOURNAL_ENTRIES * 4u;
    put32(journal + addresses_offset, main_base);
    put32(journal + addresses_offset + 4, main_base + 1u);
}

inline void write_nat(std::vector<std::byte>& image,
                      const Geometry& geometry, bool valid_nat) {
    for (uint32_t block_index = 0; block_index < geometry.nat_blocks();
         ++block_index) {
        std::byte* block =
            image.data() + (geometry.nat_pack_start() + block_index) *
                               BLOCK_SIZE;
        std::memset(block, 0, BLOCK_SIZE);
        for (uint32_t i = 0; i < NAT_PER_BLOCK; ++i) {
            const uint32_t nid = block_index * NAT_PER_BLOCK + i;
            if (nid >= geometry.nid_count) break;
            auto* entry = reinterpret_cast<uint8_t*>(block) + i * 9u;
            const uint32_t ino = !valid_nat ? nid : (nid <= 3 ? 0 : 3);
            entry[0] = static_cast<uint8_t>(nid);
            put32(reinterpret_cast<std::byte*>(entry + 1), ino);
            put32(reinterpret_cast<std::byte*>(entry + 8), f2fsro::NULL_ADDR);
        }
    }
}

inline void write_sit(std::vector<std::byte>& image,
                      const Geometry& geometry) {
    for (uint32_t block_index = 0; block_index < geometry.sit_blocks();
         ++block_index) {
        std::byte* block =
            image.data() + (geometry.sit_pack_start() + block_index) *
                               BLOCK_SIZE;
        std::memset(block, 0, BLOCK_SIZE);
        for (uint32_t i = 0; i < SIT_PER_BLOCK; ++i) {
            const uint32_t segment = block_index * SIT_PER_BLOCK + i;
            if (segment >= geometry.main_segments) break;
            std::byte* entry = block + i * 122u;
            put16(entry, 1);
            entry[2] = std::byte{1};
        }
    }
}

inline Geometry make_geometry(uint32_t total_blocks, uint32_t main_segments,
                              uint32_t nid_count,
                              uint32_t blocks_per_segment = 512) {
    Geometry geometry;
    geometry.total_blocks = total_blocks;
    geometry.main_segments = main_segments;
    geometry.nid_count = nid_count;
    geometry.blocks_per_segment = blocks_per_segment;
    return geometry;
}

inline VectorReader make_valid_image(const ImageOptions& options = {}) {
    Geometry small = make_geometry(5120, options.main_segments_override ?
                                   options.main_segments_override : 5,
                                   options.nid_count_override ?
                                   options.nid_count_override : 600);
    std::vector<std::byte> image(
        size_t{small.total_blocks} * BLOCK_SIZE, std::byte{});
    write_superblock(image, small);
    write_checkpoint(image, small, 0, options.first_version,
                     options.first_valid);
    write_checkpoint(image, small, 1, options.second_version,
                     options.second_valid);
    write_nat_journal(image, 0, small.main_pack_start());
    write_nat_journal(image, 1, small.main_pack_start());
    write_nat(image, small, options.valid_nat);
    write_sit(image, small);
    return VectorReader(std::move(image));
}

inline Geometry benchmark_geometry() {
    Geometry geometry;
    geometry.total_blocks = 32768;
    geometry.nid_count = 20000;
    geometry.blocks_per_segment = 512;
    geometry.main_segments = 59;
    return geometry;
}

inline VectorReader make_benchmark_image() {
    const Geometry geometry = benchmark_geometry();
    std::vector<std::byte> image(
        size_t{geometry.total_blocks} * BLOCK_SIZE, std::byte{});
    write_superblock(image, geometry);
    write_checkpoint(image, geometry, 0, 10, true);
    write_checkpoint(image, geometry, 1, 11, true);
    write_nat_journal(image, 0, geometry.main_pack_start());
    write_nat_journal(image, 1, geometry.main_pack_start());
    write_nat(image, geometry, true);
    write_sit(image, geometry);
    return VectorReader(std::move(image));
}

}  // namespace f2fsro_test
