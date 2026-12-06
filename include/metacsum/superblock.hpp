#ifndef METACSUM_SUPERBLOCK_HPP
#define METACSUM_SUPERBLOCK_HPP

#include <array>
#include <cstdint>

#include "metacsum/types.hpp"

namespace metacsum {

// Persistent volume identity. The checksum seed is an independently stored
// field: it is derived once from the initial fs_uuid at format time and is
// never rewritten when the UUID changes, so metadata checksums stay valid.
class Superblock {
public:
    static constexpr std::size_t ON_DISK_SIZE = 32;

    Superblock() = default;

    // Format: derive and persist crc32c(~0, uuid) as the metadata seed.
    void format(const std::uint8_t uuid[UUID_SIZE]);

    // Online UUID change. The stored seed is deliberately left untouched,
    // therefore every existing metadata checksum remains verifiable.
    void set_uuid_online(const std::uint8_t new_uuid[UUID_SIZE]);

    std::uint32_t seed() const noexcept { return seed_; }
    const std::array<std::uint8_t, UUID_SIZE>& uuid() const noexcept {
        return uuid_;
    }

    void serialize(std::uint8_t out[ON_DISK_SIZE]) const;
    VerifyCode deserialize(const std::uint8_t in[ON_DISK_SIZE]);

private:
    std::array<std::uint8_t, UUID_SIZE> uuid_{};
    std::uint32_t seed_ = 0;
};

}  // namespace metacsum

#endif
