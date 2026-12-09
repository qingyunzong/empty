#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <span>
#include <vector>

namespace mk {

using Bytes = std::vector<std::uint8_t>;

std::uint32_t crc32_ieee(const void* data, std::size_t size);
std::uint32_t crc32_ieee(std::span<const std::uint8_t> data);
std::uint32_t crc32_file(const std::filesystem::path& path);

}  // namespace mk
