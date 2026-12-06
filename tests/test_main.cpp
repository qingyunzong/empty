#include "test_framework.hpp"

using namespace metacsum::test;

void crc_known_vectors();
void crc_matches_reference();
void crc_incremental_equals_oneshot();
void crc_seed_chain_and_le32();
void endian_roundtrip();
void endian_golden_layout();
void superblock_format_and_roundtrip();
void superblock_bad_magic_rejected();
void superblock_online_uuid_keeps_seed();
void inode_roundtrip_and_split_checksum();
void inode_exhaustive_bitflip_detection();
void inode_reuse_bumps_generation();
void extent_roundtrip_and_identity();
void directory_roundtrip_and_tail_magic();
void directory_rejects_overflow();
void bitmap_roundtrip_and_block_identity();
void misdirected_write_swap_fully_detected();
void inode_swap_detected();
void lost_write_stale_generation_blocked();
void random_bit_flips_always_detected();
void online_uuid_change_keeps_checksums_valid();

TEST_MAIN_BEGIN()
    RUN_SUITE(crc_known_vectors);
    RUN_SUITE(crc_matches_reference);
    RUN_SUITE(crc_incremental_equals_oneshot);
    RUN_SUITE(crc_seed_chain_and_le32);
    RUN_SUITE(endian_roundtrip);
    RUN_SUITE(endian_golden_layout);
    RUN_SUITE(superblock_format_and_roundtrip);
    RUN_SUITE(superblock_bad_magic_rejected);
    RUN_SUITE(superblock_online_uuid_keeps_seed);
    RUN_SUITE(inode_roundtrip_and_split_checksum);
    RUN_SUITE(inode_exhaustive_bitflip_detection);
    RUN_SUITE(inode_reuse_bumps_generation);
    RUN_SUITE(extent_roundtrip_and_identity);
    RUN_SUITE(directory_roundtrip_and_tail_magic);
    RUN_SUITE(directory_rejects_overflow);
    RUN_SUITE(bitmap_roundtrip_and_block_identity);
    RUN_SUITE(misdirected_write_swap_fully_detected);
    RUN_SUITE(inode_swap_detected);
    RUN_SUITE(lost_write_stale_generation_blocked);
    RUN_SUITE(random_bit_flips_always_detected);
    RUN_SUITE(online_uuid_change_keeps_checksums_valid);
TEST_MAIN_END()
