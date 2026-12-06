#ifndef BCFS_CRC32_H
#define BCFS_CRC32_H

#include <cstddef>
#include <cstdint>

namespace bcfs {

// IEEE 802.3 CRC-32 (same polynomial as zlib/PNG), standard library only.
[[nodiscard]] uint32_t crc32_ieee(const void* data, std::size_t len,
                                  uint32_t crc = 0u) noexcept;

}  // namespace bcfs

#endif  // BCFS_CRC32_H
