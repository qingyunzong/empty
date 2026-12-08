#pragma once

#include <cstdint>
#include <span>

#include "f2fs_readonly/parser.h"

namespace f2fsro::detail {

#pragma pack(push, 1)

struct RawSuperblock {
    uint32_t magic;
    uint32_t major_ver;
    uint32_t minor_ver;
    uint32_t log_sectorsize;
    uint32_t log_sectors_per_block;
    uint32_t log_blocksize;
    uint32_t log_blocks_per_seg;
    uint32_t segs_per_sec;
    uint32_t sec_count;
    uint32_t death_sec_count;
    uint32_t nid_count;
    uint32_t inode_count;
    uint32_t total_log_block_count;
    uint32_t root_inode_nid;
    uint32_t node_nid_count;
    uint32_t mode;
    uint32_t active_logs;
    uint32_t user_quota_inode;
    uint32_t valid_checkpoint_count;
    uint32_t active_node_logs;
    uint32_t pack_start_block;
    uint32_t cp_pack_start_block;
    uint32_t sit_pack_start_block;
    uint32_t nat_pack_start_block;
    uint32_t ssa_pack_start_block;
    uint32_t main_pack_start_block;
    uint32_t dirty_nats;
    uint32_t dirty_nodes;
    uint32_t dirty_dents;
    uint32_t dirty_sits;
    uint32_t nat_bits;
    uint32_t nat_vert_bitmap;
    uint32_t nat_bitmap[256];
    uint32_t io_bits;
    uint32_t io_vert_bitmap;
    uint32_t io_bitmap[256];
    uint32_t volume_identifier[4];
    uint16_t volume_label[512];
    uint32_t extension_count;
    uint32_t setuid;
    uint32_t setgid;
    uint32_t reserved_blocks;
    uint32_t overprov_segments;
    uint32_t lifetime_volume_identifier[2];
    uint32_t current_seg[3][2];
    uint32_t segment_allocation[3][2];
    uint32_t garbage_segments;
    uint32_t checkpoint_version;
    uint32_t cp_pack_total_block_count;
    uint32_t cp_pack_start_trace[2];
    uint32_t cp_pack_block_count;
    uint32_t checkpoint_present;
};

struct RawNatEntry {
    uint8_t bytes[9];
};

struct RawSitEntry {
    uint16_t valid_block_count;
    uint8_t valid_map[120];
};

#pragma pack(pop)

constexpr uint32_t CP_CRC_OFFSET = 1196u;
constexpr uint32_t CP_MAGIC_OFFSET = 1200u;
constexpr uint32_t SUPERBLOCK_OFFSET = 768u;
constexpr uint32_t CP_RESERVED_BLOCKS = 1024u;

constexpr uint32_t CP_CHECKPOINT_VER = 0u;
constexpr uint32_t CP_CP_PAYLOAD = 768u;
constexpr uint32_t CP_SIT_BASE_ADDR = 772u;
constexpr uint32_t CP_SIT_BLOCKS = 776u;
constexpr uint32_t CP_NAT_BASE_ADDR = 780u;
constexpr uint32_t CP_NAT_BLOCKS = 784u;
constexpr uint32_t CP_SSA_BASE_ADDR = 788u;
constexpr uint32_t CP_SSA_BLOCKS = 792u;
constexpr uint32_t CP_MAIN_BLKADDR = 796u;

constexpr uint32_t SB_LOG_BLOCKSIZE = 20u;
constexpr uint32_t SB_LOG_SECTORSIZE = 12u;
constexpr uint32_t SB_LOG_SECTORS_PER_BLOCK = 16u;
constexpr uint32_t SB_LOG_BLOCKS_PER_SEG = 24u;
constexpr uint32_t SB_SEGS_PER_SEC = 28u;
constexpr uint32_t SB_SEC_COUNT = 32u;
constexpr uint32_t SB_NID_COUNT = 40u;
constexpr uint32_t SB_TOTAL_LOG_BLOCK_COUNT = 48u;
constexpr uint32_t SB_CP_PACK_START_BLOCK = 84u;
constexpr uint32_t SB_SIT_PACK_START_BLOCK = 88u;
constexpr uint32_t SB_NAT_PACK_START_BLOCK = 92u;
constexpr uint32_t SB_SSA_PACK_START_BLOCK = 96u;
constexpr uint32_t SB_MAIN_PACK_START_BLOCK = 100u;

static_assert(sizeof(RawSuperblock) == 3328u);
static_assert(sizeof(RawNatEntry) == 9u);
static_assert(sizeof(RawSitEntry) == 122u);

uint32_t le32_at(const std::byte* p) noexcept;
uint16_t le16_at(const std::byte* p) noexcept;
uint64_t le64_at(const std::byte* p) noexcept;
uint32_t crc32_le(std::span<const std::byte> bytes, uint32_t seed = 0) noexcept;
uint16_t popcount128(const uint8_t bitmap[120], uint32_t valid_bits) noexcept;

}  // namespace f2fsro::detail
