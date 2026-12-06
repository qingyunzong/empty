#include <array>
#include <cstdint>
#include <cstring>

#include "metacsum/codec.hpp"
#include "metacsum/crc32c.hpp"
#include "metacsum/endian.hpp"
#include "metacsum/faults.hpp"
#include "metacsum/types.hpp"
#include "test_framework.hpp"

using namespace metacsum;

namespace {

std::uint32_t make_seed(std::uint8_t base) {
    std::array<std::uint8_t, UUID_SIZE> uuid{};
    for (std::size_t i = 0; i < uuid.size(); ++i) {
        uuid[i] = static_cast<std::uint8_t>(base + i);
    }
    return crc32c_seed_from_uuid(uuid.data());
}

InodeInfo sample_inode(std::uint32_t ino, std::uint32_t generation) {
    InodeInfo info;
    info.ino = ino;
    info.generation = generation;
    info.mode = 0x81A4u;
    info.size_lo = 4096u;
    info.flags = 0x400000u;
    return info;
}

}  // namespace

// ---------------------------------------------------------------------------
// Inode
// ---------------------------------------------------------------------------

TEST_SUITE(inode_roundtrip_and_split_checksum) {
    const std::uint32_t seed = make_seed(0x01);
    InodeInfo info = sample_inode(11u, 5u);
    std::uint8_t raw[INODE_SIZE] = {};
    inode_encode(raw, info, seed);

    CHECK(inode_verify(raw, info.ino, info.generation, seed).ok());

    InodeInfo decoded;
    CHECK(inode_decode(raw, decoded));
    CHECK_EQ(decoded.ino, info.ino);
    CHECK_EQ(decoded.generation, info.generation);
    CHECK_EQ(decoded.mode, info.mode);
    CHECK_EQ(decoded.size_lo, info.size_lo);
    CHECK_EQ(decoded.flags, info.flags);

    // 16-bit low + 16-bit high split storage at fixed offsets.
    const std::uint32_t checksum = inode_read_checksum(raw);
    CHECK_EQ(load_le16(raw + INODE_OFF_CHECKSUM_LO),
             static_cast<std::uint16_t>(checksum & 0xFFFFu));
    CHECK_EQ(load_le16(raw + INODE_OFF_CHECKSUM_HI),
             static_cast<std::uint16_t>((checksum >> 16) & 0xFFFFu));

    // Wrong identity inputs must fail rather than silently pass.
    CHECK(!inode_verify(raw, info.ino + 1u, info.generation, seed).ok());
    CHECK(!inode_verify(raw, info.ino, info.generation + 1u, seed).ok());
    CHECK(!inode_verify(raw, info.ino, info.generation, seed ^ 1u).ok());
}

TEST_SUITE(inode_exhaustive_bitflip_detection) {
    const std::uint32_t seed = make_seed(0x02);
    InodeInfo info = sample_inode(12u, 9u);
    std::uint8_t original[INODE_SIZE] = {};
    inode_encode(original, info, seed);

    for (std::size_t byte_index = 0; byte_index < INODE_SIZE;
         ++byte_index) {
        for (unsigned bit = 0; bit < 8u; ++bit) {
            std::uint8_t damaged[INODE_SIZE];
            std::memcpy(damaged, original, INODE_SIZE);
            damaged[byte_index] = static_cast<std::uint8_t>(
                damaged[byte_index] ^ static_cast<std::uint8_t>(1u << bit));
            CHECK(!inode_verify(damaged, info.ino, info.generation, seed)
                       .ok());
        }
    }
}

TEST_SUITE(inode_reuse_bumps_generation) {
    const std::uint32_t seed = make_seed(0x03);
    InodeInfo info = sample_inode(13u, 20u);

    std::uint8_t stale[INODE_SIZE] = {};
    inode_encode(stale, info, seed);
    CHECK(inode_verify(stale, info.ino, info.generation, seed).ok());

    std::uint8_t current[INODE_SIZE] = {};
    std::memcpy(current, stale, INODE_SIZE);
    inode_reuse(current, info, seed);
    CHECK_EQ(info.generation, 21u);
    CHECK(inode_verify(current, info.ino, info.generation, seed).ok());

    // The residual old-generation image stops verifying immediately.
    const VerifyReport stale_report =
        inode_verify(stale, info.ino, info.generation, seed);
    CHECK(!stale_report.ok());
    CHECK(stale_report.code == VerifyCode::BadChecksum);
}

// ---------------------------------------------------------------------------
// Extent tree node
// ---------------------------------------------------------------------------

TEST_SUITE(extent_roundtrip_and_identity) {
    const std::uint32_t seed = make_seed(0x04);
    std::array<std::uint8_t, BLOCK_SIZE> block{};
    const ExtentEntry entries[3] = {
        {0u, 4u, 1000u}, {4u, 8u, 2000u}, {12u, 1u, 0xFFFFFFFFFFull}};
    extent_encode(block.data(), 21u, 3u, 7u, 0u, entries, 3u, seed);

    CHECK(extent_verify(block.data(), 21u, 3u, 7u, seed).ok());
    CHECK(!extent_verify(block.data(), 22u, 3u, 7u, seed).ok());
    CHECK(!extent_verify(block.data(), 21u, 4u, 7u, seed).ok());
    CHECK(!extent_verify(block.data(), 21u, 3u, 8u, seed).ok());
    CHECK(!extent_verify(block.data(), 21u, 3u, 7u, seed ^ 0x10u).ok());

    std::array<std::uint8_t, BLOCK_SIZE> damaged = block;
    FaultEngine rng(1234u);
    rng.inject_random_bit_flip(damaged.data(), BLOCK_SIZE);
    CHECK(!extent_verify(damaged.data(), 21u, 3u, 7u, seed).ok());

    std::array<std::uint8_t, BLOCK_SIZE> magic_broken = block;
    magic_broken[EXT_OFF_MAGIC] =
        static_cast<std::uint8_t>(magic_broken[EXT_OFF_MAGIC] ^ 0xFFu);
    CHECK(extent_verify(magic_broken.data(), 21u, 3u, 7u, seed).code ==
          VerifyCode::BadExtentMagic);
}

// ---------------------------------------------------------------------------
// Directory block
// ---------------------------------------------------------------------------

TEST_SUITE(directory_roundtrip_and_tail_magic) {
    const std::uint32_t seed = make_seed(0x05);
    std::array<std::uint8_t, BLOCK_SIZE> block{};
    const std::uint8_t name_dot[] = {'.'};
    const std::uint8_t name_file[] = {'f', 'i', 'l', 'e', '.', 't', 'x', 't'};
    const DirEntry entries[2] = {
        {30u, 2u, name_dot, 1u},
        {31u, 1u, name_file, static_cast<std::uint8_t>(sizeof(name_file))}};

    CHECK(directory_encode(block.data(), 40u, 6u, entries, 2u, seed));
    CHECK(directory_verify(block.data(), 40u, 6u, seed).ok());
    CHECK(!directory_verify(block.data(), 41u, 6u, seed).ok());
    CHECK(!directory_verify(block.data(), 40u, 7u, seed).ok());
    CHECK(!directory_verify(block.data(), 40u, 6u, seed ^ 2u).ok());

    const std::uint8_t* tail =
        block.data() + BLOCK_SIZE - DIR_TAIL_SIZE;
    CHECK_EQ(load_le16(tail + DIR_TAIL_OFF_REC_LEN), DIR_TAIL_REC_LEN);
    CHECK_EQ(tail[DIR_TAIL_OFF_FILE_TYPE], DIR_TAIL_FILE_TYPE);

    std::array<std::uint8_t, BLOCK_SIZE> damaged = block;
    FaultEngine rng(5678u);
    rng.inject_random_bit_flip(damaged.data(), BLOCK_SIZE);
    CHECK(!directory_verify(damaged.data(), 40u, 6u, seed).ok());

    std::array<std::uint8_t, BLOCK_SIZE> tail_broken = block;
    tail_broken[BLOCK_SIZE - DIR_TAIL_SIZE + DIR_TAIL_OFF_FILE_TYPE] = 0;
    CHECK(directory_verify(tail_broken.data(), 40u, 6u, seed).code ==
          VerifyCode::BadDirTailMagic);
}

TEST_SUITE(directory_rejects_overflow) {
    const std::uint32_t seed = make_seed(0x06);
    std::array<std::uint8_t, BLOCK_SIZE> block{};
    DirEntry huge[600];
    std::uint8_t names[600][20];
    for (int i = 0; i < 600; ++i) {
        names[i][0] = 'a';
        huge[i] = DirEntry{
            static_cast<std::uint32_t>(static_cast<unsigned>(i) + 1u), 1u,
            names[i], 20u};
    }
    CHECK(!directory_encode(block.data(), 40u, 6u, huge, 600u, seed));
}

// ---------------------------------------------------------------------------
// Bitmap block
// ---------------------------------------------------------------------------

TEST_SUITE(bitmap_roundtrip_and_block_identity) {
    const std::uint32_t seed = make_seed(0x07);
    std::array<std::uint8_t, BITMAP_PAYLOAD_SIZE> payload{};
    FaultEngine rng(99u);
    rng.fill_random(payload.data(), payload.size());
    payload[0] = 0x0Fu;

    std::array<std::uint8_t, BLOCK_SIZE> block{};
    bitmap_encode(block.data(), payload.data(), 1234u, seed);
    CHECK(bitmap_verify(block.data(), 1234u, seed).ok());
    CHECK(!bitmap_verify(block.data(), 1235u, seed).ok());
    CHECK(!bitmap_verify(block.data(), 1234u, seed ^ 3u).ok());
    CHECK(std::memcmp(block.data(), payload.data(),
                      BITMAP_PAYLOAD_SIZE) == 0);

    std::array<std::uint8_t, BLOCK_SIZE> damaged = block;
    rng.inject_random_bit_flip(damaged.data(), BLOCK_SIZE);
    CHECK(!bitmap_verify(damaged.data(), 1234u, seed).ok());
}
