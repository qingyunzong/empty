#pragma once

#include <array>
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>

#include "hammer2/sha256.hpp"

namespace hammer2 {

inline constexpr std::uint32_t kBlockRefBytes = 128;
inline constexpr std::uint32_t kSha256Bytes = 32;

inline constexpr std::uint32_t kGranuleShift = 14;
inline constexpr std::uint64_t kGranuleSize = std::uint64_t{1} << kGranuleShift;

inline constexpr std::uint32_t kZoneShift = 22;
inline constexpr std::uint64_t kZoneSize = std::uint64_t{1} << kZoneShift;
inline constexpr std::uint32_t kGranulesPerZone =
    static_cast<std::uint32_t>(kZoneSize / kGranuleSize);

inline constexpr std::uint32_t kMinBlockShift = 10; // 1 KiB
inline constexpr std::uint32_t kMaxBlockShift = 16; // 64 KiB

inline constexpr std::uint32_t kSuperBlockSlotCount = 4;
inline constexpr std::uint64_t kSuperBlockSlotStride = std::uint64_t{1} << 16; // 64 KiB
inline constexpr std::uint64_t kStorageDataBase = kZoneSize; // Keep volume headers in first 4 MiB.

enum class BlockType : std::uint32_t {
    Invalid = 0,
    FreemapLeaf = 1,
    FreemapIndex = 2,
    TreeNode = 3,
    LeafNode = 4,
    DataBlock = 5,
    SuperBlock = 6
};

enum class GranuleState : std::uint8_t {
    Unalloc = 0,
    Reserved = 1,
    Allocated = 2,
    FreePending = 3
};

constexpr std::uint32_t block_size_from_radix(std::uint32_t radix) {
    return std::uint32_t{1} << radix;
}

constexpr bool valid_block_radix(std::uint32_t radix) {
    return radix >= kMinBlockShift && radix <= kMaxBlockShift;
}

constexpr std::uint32_t granule_count_for_radix(std::uint32_t radix) {
    const std::uint32_t block_bytes = block_size_from_radix(radix);
    return (block_bytes + static_cast<std::uint32_t>(kGranuleSize) - 1U) /
           static_cast<std::uint32_t>(kGranuleSize);
}

inline const char* granule_state_name(GranuleState state) {
    switch (state) {
    case GranuleState::Unalloc:
        return "UNALLOC";
    case GranuleState::Reserved:
        return "RESERVED";
    case GranuleState::Allocated:
        return "ALLOCATED";
    case GranuleState::FreePending:
        return "FREE_PENDING";
    }
    return "UNKNOWN";
}

struct alignas(8) BlockRef {
    std::uint64_t offset = 0;
    std::uint64_t mirror_tid = 0;
    std::uint32_t radix = 0;
    BlockType type = BlockType::Invalid;
    Sha256Digest hash{};
    std::array<std::uint8_t, 72> reserved{};

    static BlockRef make(std::uint64_t physical_offset,
                         std::uint32_t radix,
                         BlockType block_type,
                         std::uint64_t tid,
                         const Sha256Digest& digest) {
        BlockRef ref;
        ref.offset = physical_offset;
        ref.mirror_tid = tid;
        ref.radix = radix;
        ref.type = block_type;
        ref.hash = digest;
        ref.reserved.fill(0);
        return ref;
    }

    bool valid() const {
        return offset != 0 && valid_block_radix(radix) &&
               type != BlockType::Invalid &&
               !std::all_of(hash.begin(), hash.end(), [](std::uint8_t value) { return value == 0; });
    }

    bool same_merkle_identity(const BlockRef& other) const {
        return mirror_tid == other.mirror_tid && constant_time_equal(hash, other.hash);
    }

    bool operator==(const BlockRef& other) const {
        return offset == other.offset && mirror_tid == other.mirror_tid &&
               radix == other.radix && type == other.type && hash == other.hash;
    }

    bool operator!=(const BlockRef& other) const {
        return !(*this == other);
    }

    std::array<std::uint8_t, kBlockRefBytes> encode() const {
        std::array<std::uint8_t, kBlockRefBytes> bytes{};
        write_le_u64(bytes.data() + 0, offset);
        write_le_u64(bytes.data() + 8, mirror_tid);
        write_le_u32(bytes.data() + 16, radix);
        write_le_u32(bytes.data() + 20, static_cast<std::uint32_t>(type));
        std::memcpy(bytes.data() + 24, hash.data(), hash.size());
        return bytes;
    }

    static BlockRef decode(const std::array<std::uint8_t, kBlockRefBytes>& bytes) {
        BlockRef ref;
        ref.offset = read_le_u64(bytes.data() + 0);
        ref.mirror_tid = read_le_u64(bytes.data() + 8);
        ref.radix = read_le_u32(bytes.data() + 16);
        ref.type = static_cast<BlockType>(read_le_u32(bytes.data() + 20));
        std::memcpy(ref.hash.data(), bytes.data() + 24, ref.hash.size());
        std::memcpy(ref.reserved.data(), bytes.data() + 56, ref.reserved.size());
        return ref;
    }

    std::string to_string() const;

    static void write_le_u16(std::uint8_t* output, std::uint16_t value) {
        output[0] = static_cast<std::uint8_t>(value & 0xffU);
        output[1] = static_cast<std::uint8_t>((value >> 8) & 0xffU);
    }

    static void write_le_u32(std::uint8_t* output, std::uint32_t value) {
        output[0] = static_cast<std::uint8_t>(value & 0xffU);
        output[1] = static_cast<std::uint8_t>((value >> 8) & 0xffU);
        output[2] = static_cast<std::uint8_t>((value >> 16) & 0xffU);
        output[3] = static_cast<std::uint8_t>((value >> 24) & 0xffU);
    }

    static void write_le_u64(std::uint8_t* output, std::uint64_t value) {
        for (std::size_t index = 0; index < 8; ++index) {
            output[index] = static_cast<std::uint8_t>((value >> (index * 8)) & 0xffULL);
        }
    }

    static std::uint16_t read_le_u16(const std::uint8_t* input) {
        return static_cast<std::uint16_t>(static_cast<std::uint16_t>(input[0]) |
                                           (static_cast<std::uint16_t>(input[1]) << 8));
    }

    static std::uint32_t read_le_u32(const std::uint8_t* input) {
        return static_cast<std::uint32_t>(input[0]) |
               (static_cast<std::uint32_t>(input[1]) << 8) |
               (static_cast<std::uint32_t>(input[2]) << 16) |
               (static_cast<std::uint32_t>(input[3]) << 24);
    }

    static std::uint64_t read_le_u64(const std::uint8_t* input) {
        std::uint64_t value = 0;
        for (std::size_t index = 0; index < 8; ++index) {
            value |= static_cast<std::uint64_t>(input[index]) << (index * 8);
        }
        return value;
    }
};

static_assert(sizeof(BlockRef) == kBlockRefBytes, "HAMMER2 BlockRef must be 128 bytes");
static_assert(alignof(BlockRef) == 8, "BlockRef must retain its natural 64-bit alignment");

} // namespace hammer2
