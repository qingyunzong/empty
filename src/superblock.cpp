#include "metacsum/superblock.hpp"

#include <cstring>

#include "metacsum/crc32c.hpp"
#include "metacsum/endian.hpp"

namespace metacsum {

namespace {
constexpr std::size_t SB_OFF_MAGIC = 0;
constexpr std::size_t SB_OFF_UUID = 4;
constexpr std::size_t SB_OFF_SEED = 20;
}  // namespace

void Superblock::format(const std::uint8_t uuid[UUID_SIZE]) {
    std::memcpy(uuid_.data(), uuid, UUID_SIZE);
    seed_ = crc32c_seed_from_uuid(uuid);
}

void Superblock::set_uuid_online(
        const std::uint8_t new_uuid[UUID_SIZE]) {
    std::memcpy(uuid_.data(), new_uuid, UUID_SIZE);
    // seed_ intentionally preserved: metadata checksums are keyed on it.
}

void Superblock::serialize(std::uint8_t out[ON_DISK_SIZE]) const {
    std::memset(out, 0, ON_DISK_SIZE);
    store_le32(out + SB_OFF_MAGIC, SUPERBLOCK_MAGIC);
    std::memcpy(out + SB_OFF_UUID, uuid_.data(), UUID_SIZE);
    store_le32(out + SB_OFF_SEED, seed_);
}

VerifyCode Superblock::deserialize(const std::uint8_t in[ON_DISK_SIZE]) {
    if (load_le32(in + SB_OFF_MAGIC) != SUPERBLOCK_MAGIC) {
        return VerifyCode::BadSuperblockMagic;
    }
    std::memcpy(uuid_.data(), in + SB_OFF_UUID, UUID_SIZE);
    seed_ = load_le32(in + SB_OFF_SEED);
    return VerifyCode::Ok;
}

}  // namespace metacsum
