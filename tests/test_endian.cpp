#include <cstdint>

#include "metacsum/endian.hpp"
#include "test_framework.hpp"

using namespace metacsum;

TEST_SUITE(endian_roundtrip) {
    std::uint8_t bytes[4] = {};

    store_le16(bytes, 0x1234u);
    CHECK_EQ(load_le16(bytes), 0x1234u);
    CHECK_EQ(bytes[0], 0x34);
    CHECK_EQ(bytes[1], 0x12);

    store_le32(bytes, 0x0A0B0C0Du);
    CHECK_EQ(load_le32(bytes), 0x0A0B0C0Du);
    CHECK_EQ(bytes[0], 0x0D);
    CHECK_EQ(bytes[1], 0x0C);
    CHECK_EQ(bytes[2], 0x0B);
    CHECK_EQ(bytes[3], 0x0A);
}

TEST_SUITE(endian_golden_layout) {
    std::uint8_t bytes[4] = {};
    store_le32(bytes, 0u);
    CHECK_EQ(bytes[0], 0);
    CHECK_EQ(bytes[3], 0);

    store_le32(bytes, 0xFFFFFFFFu);
    CHECK_EQ(bytes[0], 0xFF);
    CHECK_EQ(bytes[3], 0xFF);
    CHECK_EQ(load_le32(bytes), 0xFFFFFFFFu);

    store_le16(bytes, 0xFFFFu);
    CHECK_EQ(load_le16(bytes), 0xFFFFu);
    CHECK_EQ(bytes[2], 0xFF);  // untouched high half stays 0xFF
}
