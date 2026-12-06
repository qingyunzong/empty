#ifndef METACSUM_CRC32C_HPP
#define METACSUM_CRC32C_HPP

#include <cstddef>
#include <cstdint>

namespace metacsum {

// Reflected Castagnoli polynomial (the normal-form value 0x1EDC6F41 is
// bit-reversed to 0x82F63B78 for shift-right implementations).
inline constexpr std::uint32_t CRC32C_POLY = 0x82F63B78u;
inline constexpr std::uint32_t CRC32C_INIT = 0xFFFFFFFFu;

// Continue a Castagnoli CRC32C calculation over [data, data+len).
// `crc` is the running, non-finalized state (initialise with CRC32C_INIT).
std::uint32_t crc32c_feed(std::uint32_t crc,
                          const std::uint8_t* data,
                          std::size_t len) noexcept;

// Standard CRC32C: crc32c(~0, data) ^ ~0.
std::uint32_t crc32c(const std::uint8_t* data, std::size_t len) noexcept;

// Feed a 32-bit integer using its fixed little-endian byte image, so the
// checksum is independent of the host byte order.
std::uint32_t crc32c_feed_le32(std::uint32_t crc,
                               std::uint32_t value) noexcept;

// ext4 layered seed: crc32c(~0, fs_uuid), kept raw (no final XOR) so it can
// seed further chained updates.
std::uint32_t crc32c_seed_from_uuid(const std::uint8_t fs_uuid[16]) noexcept;

}  // namespace metacsum

#endif
