#pragma once

#include <cstddef>
#include <cstdint>

namespace metric_downsample::crc32 {

std::uint32_t update(std::uint32_t crc, const void* data, std::size_t size);
std::uint32_t compute(const void* data, std::size_t size);

}  // namespace metric_downsample::crc32
