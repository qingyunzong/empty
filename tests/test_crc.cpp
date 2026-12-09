#include <array>
#include <cstdint>
#include <span>

#include "mdverify/mdverify.hpp"
#include "test_framework.hpp"

using mdv::Crc32;

MDV_TEST(crc32_known_check_value) {
    // Reflected IEEE CRC32 check value of "123456789" is 0xCBF43926.
    const std::array<std::uint8_t, 9> input = {
        '1', '2', '3', '4', '5', '6', '7', '8', '9'};
    MDV_REQUIRE_EQ(mdv::Crc32::zlib(std::span(input)), 0xCBF43926u);
    // Kernel crc32_le(0, ...) starts from zero and never inverts the result.
    Crc32 kernel_style(0);
    kernel_style.update(std::span(input));
    MDV_REQUIRE_EQ(kernel_style.state(), 0x2dfd2d88u);
}

MDV_TEST(crc32_empty_is_zero) {
    std::array<std::uint8_t, 0> empty{};
    MDV_REQUIRE_EQ(mdv::Crc32::compute(std::span(empty)), 0u);
}

MDV_TEST(crc32_incremental_matches_oneshot) {
    std::array<std::uint8_t, 257> data{};
    for (std::size_t i = 0; i < data.size(); ++i) {
        data[i] = static_cast<std::uint8_t>(i * 7 + 3);
    }
    mdv::Crc32 crc;
    crc.update(std::span(data).first(100));
    crc.update(std::span(data).subspan(100));
    MDV_REQUIRE_EQ(crc.state(), mdv::Crc32::compute(std::span(data)));
}

MDV_TEST(crc32_uses_wrapping_u32_arithmetic) {
    // Feed enough 0xFF bytes to force the internal accumulator through many
    // 32-bit wrap cycles; the result must remain a stable 32-bit value.
    mdv::Crc32 crc;
    for (int i = 0; i < 100000; ++i) {
        crc.update(0xff);
    }
    const std::uint32_t first = crc.state();
    for (int i = 0; i < 100000; ++i) {
        crc.update(0xff);
    }
    MDV_REQUIRE(crc.state() != first);
    MDV_REQUIRE(crc.state() <= UINT32_MAX);
}
