#pragma once

#include <cstddef>
#include <cstdint>

namespace drbdal {

// CRC-32C (Castagnoli), reflected, init/xorout = 0xFFFFFFFF.
uint32_t crc32c(const uint8_t* data, std::size_t length);

// Continues a raw CRC register (no final XOR applied).
uint32_t crc32cUpdate(uint32_t crc, const uint8_t* data, std::size_t length);

}  // namespace drbdal
