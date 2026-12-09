#pragma once

#include <cstddef>
#include <cstdint>
#include <span>

namespace lve {

std::uint32_t crc32_ieee(const void* data, std::size_t size, std::uint32_t initial = 0);
std::uint32_t crc32_ieee(std::span<const std::byte> data, std::uint32_t initial = 0);

}  // namespace lve
