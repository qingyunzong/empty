#include <array>
#include <cstdint>
#include <cstring>

#include "metacsum/codec.hpp"
#include "metacsum/crc32c.hpp"
#include "metacsum/faults.hpp"
#include "metacsum/superblock.hpp"
#include "metacsum/types.hpp"
#include "test_framework.hpp"

using namespace metacsum;

namespace {

std::uint32_t seed_of(std::uint8_t base) {
    std::array<std::uint8_t, UUID_SIZE> uuid{};
    for (std::size_t i = 0; i < uuid.size(); ++i) {
        uuid[i] = static_cast<std::uint8_t>(base + i);
    }
    return crc32c_seed_from_uuid(uuid.data());
}

}  // namespace

// Two correctly-stamped blocks swap physical locations. Every read at the
// expected logical position must reject the misdirected write.
TEST_SUITE(misdirected_write_swap_fully_detected) {
    const std::uint32_t seed = seed_of(0x40);
    FaultEngine rng(0xC0FFEEull);

    std::array<std::uint8_t, BLOCK_SIZE> bitmap_a{};
    std::array<std::uint8_t, BLOCK_SIZE> bitmap_b{};
    std::array<std::uint8_t, BITMAP_PAYLOAD_SIZE> payload_a{};
    std::array<std::uint8_t, BITMAP_PAYLOAD_SIZE> payload_b{};
    rng.fill_random(payload_a.data(), payload_a.size());
    rng.fill_random(payload_b.data(), payload_b.size());
    bitmap_encode(bitmap_a.data(), payload_a.data(), 100u, seed);
    bitmap_encode(bitmap_b.data(), payload_b.data(), 200u, seed);

    FaultEngine::inject_block_swap(bitmap_a.data(), bitmap_b.data(),
                                   BLOCK_SIZE);
    CHECK(!bitmap_verify(bitmap_a.data(), 100u, seed).ok());
    CHECK(!bitmap_verify(bitmap_b.data(), 200u, seed).ok());
    // Each swapped image is still valid at its true logical identity.
    CHECK(bitmap_verify(bitmap_a.data(), 200u, seed).ok());
    CHECK(bitmap_verify(bitmap_b.data(), 100u, seed).ok());

    // Extent nodes sharing one inode but distinct logical block numbers.
    std::array<std::uint8_t, BLOCK_SIZE> ext_a{};
    std::array<std::uint8_t, BLOCK_SIZE> ext_b{};
    ExtentEntry entry{0u, 1u, 55u};
    extent_encode(ext_a.data(), 9u, 2u, 0u, 0u, &entry, 1u, seed);
    extent_encode(ext_b.data(), 9u, 2u, 1u, 0u, &entry, 1u, seed);
    FaultEngine::inject_block_swap(ext_a.data(), ext_b.data(),
                                   BLOCK_SIZE);
    CHECK(!extent_verify(ext_a.data(), 9u, 2u, 0u, seed).ok());
    CHECK(!extent_verify(ext_b.data(), 9u, 2u, 1u, seed).ok());

    // Directory blocks owned by different inodes.
    std::array<std::uint8_t, BLOCK_SIZE> dir_a{};
    std::array<std::uint8_t, BLOCK_SIZE> dir_b{};
    const std::uint8_t name[] = {'d'};
    const DirEntry record{1u, 1u, name, 1u};
    CHECK(directory_encode(dir_a.data(), 50u, 1u, &record, 1u, seed));
    CHECK(directory_encode(dir_b.data(), 60u, 1u, &record, 1u, seed));
    FaultEngine::inject_block_swap(dir_a.data(), dir_b.data(),
                                   BLOCK_SIZE);
    CHECK(!directory_verify(dir_a.data(), 50u, 1u, seed).ok());
    CHECK(!directory_verify(dir_b.data(), 60u, 1u, seed).ok());

    // Cross-type swaps cannot masquerade: magic and identity both fail.
    std::array<std::uint8_t, BLOCK_SIZE> ext_copy = ext_a;
    std::array<std::uint8_t, BLOCK_SIZE> dir_copy = dir_a;
    FaultEngine::inject_block_swap(ext_copy.data(), dir_copy.data(),
                                   BLOCK_SIZE);
    CHECK(!extent_verify(ext_copy.data(), 9u, 2u, 0u, seed).ok());
    CHECK(!directory_verify(dir_copy.data(), 50u, 1u, seed).ok());
}

TEST_SUITE(inode_swap_detected) {
    const std::uint32_t seed = seed_of(0x41);
    InodeInfo first = [] {
        InodeInfo info;
        info.ino = 1u;
        info.generation = 1u;
        return info;
    }();
    InodeInfo second = [] {
        InodeInfo info;
        info.ino = 2u;
        info.generation = 1u;
        return info;
    }();

    std::array<std::uint8_t, INODE_SIZE> inode_a{};
    std::array<std::uint8_t, INODE_SIZE> inode_b{};
    inode_encode(inode_a.data(), first, seed);
    inode_encode(inode_b.data(), second, seed);

    FaultEngine::inject_block_swap(inode_a.data(), inode_b.data(),
                                   INODE_SIZE);
    CHECK(!inode_verify(inode_a.data(), first.ino, first.generation, seed)
               .ok());
    CHECK(!inode_verify(inode_b.data(), second.ino, second.generation, seed)
               .ok());
    CHECK(inode_verify(inode_a.data(), second.ino, second.generation, seed)
              .ok());
}

// Lost write: an old-generation residual block is rewritten over the current
// location. The generation-chained checksums reject it on read.
TEST_SUITE(lost_write_stale_generation_blocked) {
    const std::uint32_t seed = seed_of(0x42);

    InodeInfo info;
    info.ino = 77u;
    info.generation = 1u;
    std::array<std::uint8_t, INODE_SIZE> stale_inode{};
    inode_encode(stale_inode.data(), info, seed);

    std::array<std::uint8_t, INODE_SIZE> current_inode{};
    inode_encode(current_inode.data(), info, seed);
    inode_reuse(current_inode.data(), info, seed);  // generation -> 2
    CHECK_EQ(info.generation, 2u);

    FaultEngine::inject_lost_write(current_inode.data(),
                                   stale_inode.data(), INODE_SIZE);
    VerifyReport report =
        inode_verify(current_inode.data(), info.ino, info.generation, seed);
    CHECK(!report.ok());
    CHECK(report.code == VerifyCode::BadChecksum);

    // Stale extent node from generation 1 must fail after reuse to gen 2.
    std::array<std::uint8_t, BLOCK_SIZE> stale_ext{};
    std::array<std::uint8_t, BLOCK_SIZE> current_ext{};
    ExtentEntry entry{0u, 2u, 900u};
    extent_encode(stale_ext.data(), info.ino, 1u, 0u, 0u, &entry, 1u, seed);
    extent_encode(current_ext.data(), info.ino, 2u, 0u, 0u, &entry, 1u,
                  seed);
    FaultEngine::inject_lost_write(current_ext.data(), stale_ext.data(),
                                   BLOCK_SIZE);
    CHECK(!extent_verify(current_ext.data(), info.ino, 2u, 0u, seed).ok());

    // Same protection applies to directory blocks keyed on the generation.
    std::array<std::uint8_t, BLOCK_SIZE> stale_dir{};
    std::array<std::uint8_t, BLOCK_SIZE> current_dir{};
    const std::uint8_t name[] = {'x'};
    const DirEntry record{info.ino, 2u, name, 1u};
    CHECK(directory_encode(stale_dir.data(), info.ino, 1u, &record, 1u,
                           seed));
    CHECK(directory_encode(current_dir.data(), info.ino, 2u, &record, 1u,
                           seed));
    FaultEngine::inject_lost_write(current_dir.data(), stale_dir.data(),
                                   BLOCK_SIZE);
    CHECK(!directory_verify(current_dir.data(), info.ino, 2u, seed).ok());
}

TEST_SUITE(random_bit_flips_always_detected) {
    const std::uint32_t seed = seed_of(0x43);
    FaultEngine rng(0xBADF00Dull);

    std::array<std::uint8_t, BLOCK_SIZE> extent{};
    ExtentEntry entry{3u, 1u, 77u};
    extent_encode(extent.data(), 5u, 8u, 3u, 1u, &entry, 1u, seed);
    for (int iteration = 0; iteration < 2000; ++iteration) {
        auto damaged = extent;
        rng.inject_random_bit_flip(damaged.data(), BLOCK_SIZE);
        CHECK(!extent_verify(damaged.data(), 5u, 8u, 3u, seed).ok());
    }

    std::array<std::uint8_t, BLOCK_SIZE> bitmap{};
    std::array<std::uint8_t, BITMAP_PAYLOAD_SIZE> payload{};
    rng.fill_random(payload.data(), payload.size());
    bitmap_encode(bitmap.data(), payload.data(), 42u, seed);
    for (int iteration = 0; iteration < 2000; ++iteration) {
        auto damaged = bitmap;
        rng.inject_random_bit_flip(damaged.data(), BLOCK_SIZE);
        CHECK(!bitmap_verify(damaged.data(), 42u, seed).ok());
    }
}

// Online UUID change: the persisted metadata_csum_seed stays constant, so no
// metadata block has to be re-stamped or re-checksummed.
TEST_SUITE(online_uuid_change_keeps_checksums_valid) {
    std::array<std::uint8_t, UUID_SIZE> old_uuid{};
    std::array<std::uint8_t, UUID_SIZE> new_uuid{};
    for (std::size_t i = 0; i < UUID_SIZE; ++i) {
        old_uuid[i] = static_cast<std::uint8_t>(0x10u + i);
        new_uuid[i] = static_cast<std::uint8_t>(0x90u - i);
    }

    Superblock sb;
    sb.format(old_uuid.data());
    const std::uint32_t seed = sb.seed();

    InodeInfo info;
    info.ino = 33u;
    info.generation = 4u;
    info.mode = 0x41EDu;
    std::array<std::uint8_t, INODE_SIZE> inode{};
    inode_encode(inode.data(), info, seed);

    std::array<std::uint8_t, BLOCK_SIZE> extent{};
    ExtentEntry ext_entry{0u, 1u, 123u};
    extent_encode(extent.data(), info.ino, info.generation, 9u, 0u,
                  &ext_entry, 1u, seed);

    std::array<std::uint8_t, BLOCK_SIZE> dir{};
    const std::uint8_t name[] = {'n'};
    const DirEntry record{info.ino, 1u, name, 1u};
    CHECK(directory_encode(dir.data(), info.ino, info.generation, &record,
                           1u, seed));

    std::array<std::uint8_t, BLOCK_SIZE> bitmap{};
    std::array<std::uint8_t, BITMAP_PAYLOAD_SIZE> payload{};
    payload[7] = 0xABu;
    bitmap_encode(bitmap.data(), payload.data(), 555u, seed);

    const auto inode_before = inode;
    const auto extent_before = extent;
    const auto dir_before = dir;
    const auto bitmap_before = bitmap;

    sb.set_uuid_online(new_uuid.data());
    CHECK_EQ(sb.seed(), seed);

    // No block bytes change at all: checksums need no recomputation.
    CHECK(std::memcmp(inode_before.data(), inode.data(), INODE_SIZE) == 0);
    CHECK(std::memcmp(extent_before.data(), extent.data(), BLOCK_SIZE) == 0);
    CHECK(std::memcmp(dir_before.data(), dir.data(), BLOCK_SIZE) == 0);
    CHECK(std::memcmp(bitmap_before.data(), bitmap.data(), BLOCK_SIZE) == 0);

    CHECK(inode_verify(inode.data(), info.ino, info.generation, seed).ok());
    CHECK(extent_verify(extent.data(), info.ino, info.generation, 9u, seed)
              .ok());
    CHECK(directory_verify(dir.data(), info.ino, info.generation, seed)
              .ok());
    CHECK(bitmap_verify(bitmap.data(), 555u, seed).ok());

    // A block stamped under a different volume seed is still rejected,
    // proving cross-volume contamination remains detectable.
    const std::uint32_t foreign_seed =
        crc32c_seed_from_uuid(new_uuid.data());
    CHECK(foreign_seed != seed);
    CHECK(!inode_verify(inode.data(), info.ino, info.generation,
                        foreign_seed)
               .ok());
}
