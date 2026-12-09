#pragma once

#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <stdexcept>

namespace sj {

// 所有异常统一使用该类型，便于嵌入方集中捕获。
class JournalError : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

inline constexpr uint32_t kPageSize = 4096;
inline constexpr uint32_t kSuperBlockSize = 4096;
inline constexpr uint32_t kSegmentHeaderSize = 64;
inline constexpr uint32_t kDefaultSlotStride = 512;
inline constexpr uint32_t kDefaultSlotsPerSegment = 64;
inline constexpr uint32_t kDefaultSegmentCount = 64;
inline constexpr uint32_t kJournalVersion = 1;

inline constexpr uint64_t kSuperMagic = 0x534A4E4C30303031ULL;   // "SJNL0001"
inline constexpr uint64_t kSegmentMagic = 0x534A534547303031ULL; // "SJSEG001"
inline constexpr uint64_t kSlotMagic = 0x534A534C4F543031ULL;    // "SJSLOT01"

inline constexpr uint64_t kFnvOffsetBasis = 14695981039346656037ULL;
inline constexpr uint64_t kFnvPrime = 1099511628211ULL;

// 磁盘格式按小端定长结构组织；在非小端平台移植时需补充字节序转换层。
static_assert(std::endian::native == std::endian::little,
              "on-disk journal format assumes little-endian");

// 单条记录的定长槽头，随后紧跟 payload，整体占用 slot_stride 字节。
struct SlotHeader {
    uint64_t magic;
    uint64_t seq;
    uint32_t payload_len;
    uint32_t reserved0;
    uint64_t checksum;
};
static_assert(sizeof(SlotHeader) == 32);
static_assert(offsetof(SlotHeader, checksum) == 24);

// 段头：每个段的第一个持久化字节，用于确认段元数据自身完整。
struct SegmentHeader {
    uint64_t magic;
    uint32_t index;
    uint32_t reserved0;
    uint64_t checksum;
    uint64_t reserved1[5];
};
static_assert(sizeof(SegmentHeader) == 64);

// 超级块，占用第一个页，记录整盘几何信息。
struct SuperBlock {
    uint64_t magic;
    uint32_t version;
    uint32_t header_size;
    uint64_t capacity_bytes;
    uint32_t segment_count;
    uint32_t slots_per_segment;
    uint32_t slot_stride;
    uint32_t reserved0;
    uint64_t checksum;
    uint64_t reserved1[2];
};
static_assert(sizeof(SuperBlock) == 64);
static_assert(offsetof(SuperBlock, checksum) == 40);

inline uint64_t fnv1a64(const uint8_t* data, size_t len,
                        uint64_t seed = kFnvOffsetBasis) noexcept {
    uint64_t hash = seed;
    for (size_t i = 0; i < len; ++i) {
        hash ^= static_cast<uint64_t>(data[i]);
        hash *= kFnvPrime;
    }
    return hash;
}

inline uint64_t checksum_bytes(const void* data, size_t len,
                               uint64_t seed = kFnvOffsetBasis) noexcept {
    return fnv1a64(static_cast<const uint8_t*>(data), len, seed);
}

// 槽位校验和覆盖“清零 checksum 字段后的槽头”以及完整 payload，
// 任何撕裂写/位腐烂都会导致恢复时校验失败并在该槽位截停。
inline uint64_t slot_checksum(const SlotHeader& header,
                              const uint8_t* payload, size_t len) noexcept {
    SlotHeader tmp = header;
    tmp.checksum = 0;
    uint64_t hash = checksum_bytes(&tmp, sizeof(tmp));
    if (len > 0) {
        hash = checksum_bytes(payload, len, hash);
    }
    return hash;
}

inline uint64_t segment_header_checksum(SegmentHeader header) noexcept {
    header.checksum = 0;
    return checksum_bytes(&header, sizeof(header));
}

inline uint64_t super_block_checksum(const SuperBlock& sb) noexcept {
    // checksum 字段位于偏移 40，之前的字节全部参与计算。
    return checksum_bytes(&sb, offsetof(SuperBlock, checksum));
}

}  // namespace sj
