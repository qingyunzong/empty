#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

namespace mini_blobdb {

// IEEE 802.3 reflected CRC-32 (the same polynomial used by zlib/PNG/gzip),
// produced with a table-driven implementation using only the standard library.
std::uint32_t Crc32(const void* data, std::size_t length,
                    std::uint32_t previous = 0);
std::uint32_t Crc32(const std::string& data,
                    std::uint32_t previous = 0);

}  // namespace mini_blobdb
