#pragma once

#include <array>
#include <cstdint>
#include <span>
#include <vector>

namespace fixture {

inline constexpr std::uint32_t kPebSize = 128U * 1024U;
inline constexpr std::uint32_t kVidOffset = 64U;
inline constexpr std::uint32_t kDataOffset = 128U;
inline constexpr std::uint32_t kLebSize = kPebSize - kDataOffset;
inline constexpr std::uint32_t kLebCount = 16U;
inline constexpr std::uint32_t kRootLnum = 10U;
inline constexpr std::uint32_t kInoLnum = 11U;
inline constexpr std::uint32_t kDataLnum = 12U;
inline constexpr std::uint32_t kDentLnum = 13U;

struct Image {
    std::vector<std::uint8_t> bytes;
    bool wrapped = false;
};

Image make_raw_ubifs();
Image make_ubi_image(std::uint32_t volume_id = 0);

std::uint32_t node_crc(std::span<const std::uint8_t> node);
std::uint32_t lpt_crc(std::span<const std::uint8_t> node);
void reseal_ubifs_node(std::vector<std::uint8_t> &image, std::uint32_t lnum,
                       std::uint32_t offset);

} // namespace fixture
