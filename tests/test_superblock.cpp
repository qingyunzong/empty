#include <array>
#include <cstdint>
#include <cstring>

#include "metacsum/crc32c.hpp"
#include "metacsum/superblock.hpp"
#include "metacsum/types.hpp"
#include "test_framework.hpp"

using namespace metacsum;

namespace {

std::array<std::uint8_t, UUID_SIZE> make_uuid(std::uint8_t base) {
    std::array<std::uint8_t, UUID_SIZE> uuid{};
    for (std::size_t i = 0; i < uuid.size(); ++i) {
        uuid[i] = static_cast<std::uint8_t>(base + i);
    }
    return uuid;
}

}  // namespace

TEST_SUITE(superblock_format_and_roundtrip) {
    const auto uuid = make_uuid(0x10);
    Superblock sb;
    sb.format(uuid.data());

    CHECK_EQ(sb.seed(), crc32c_seed_from_uuid(uuid.data()));
    CHECK(std::memcmp(sb.uuid().data(), uuid.data(), UUID_SIZE) == 0);

    std::uint8_t disk[Superblock::ON_DISK_SIZE] = {};
    sb.serialize(disk);

    Superblock restored;
    CHECK(restored.deserialize(disk) == VerifyCode::Ok);
    CHECK_EQ(restored.seed(), sb.seed());
    CHECK(std::memcmp(restored.uuid().data(), uuid.data(), UUID_SIZE) == 0);
}

TEST_SUITE(superblock_bad_magic_rejected) {
    const auto uuid = make_uuid(0x20);
    Superblock sb;
    sb.format(uuid.data());

    std::uint8_t disk[Superblock::ON_DISK_SIZE] = {};
    sb.serialize(disk);
    disk[0] = static_cast<std::uint8_t>(disk[0] ^ 0x01u);

    Superblock restored;
    CHECK(restored.deserialize(disk) ==
          VerifyCode::BadSuperblockMagic);
}

TEST_SUITE(superblock_online_uuid_keeps_seed) {
    const auto old_uuid = make_uuid(0x30);
    const auto new_uuid = make_uuid(0x70);

    Superblock sb;
    sb.format(old_uuid.data());
    const std::uint32_t original_seed = sb.seed();

    sb.set_uuid_online(new_uuid.data());
    CHECK(std::memcmp(sb.uuid().data(), new_uuid.data(), UUID_SIZE) == 0);
    CHECK_EQ(sb.seed(), original_seed);

    std::uint8_t disk[Superblock::ON_DISK_SIZE] = {};
    sb.serialize(disk);
    Superblock restored;
    CHECK(restored.deserialize(disk) == VerifyCode::Ok);
    CHECK_EQ(restored.seed(), original_seed);
    CHECK(std::memcmp(restored.uuid().data(), new_uuid.data(),
                      UUID_SIZE) == 0);
}
