#include "test_framework.hpp"

#include <string>

#include "drbdal/crc32c.hpp"

namespace {

uint32_t crcOf(const std::string& text) {
    return drbdal::crc32c(reinterpret_cast<const uint8_t*>(text.data()),
                          text.size());
}

}  // namespace

TEST_CASE(crc32c_known_vectors) {
    CHECK_EQ(drbdal::crc32c(nullptr, 0u), 0x00000000u);
    CHECK_EQ(crcOf("123456789"), 0xE3069283u);
    CHECK_EQ(crcOf(std::string(32, '\0')), 0x8A9136AAu);
    CHECK_EQ(crcOf("The quick brown fox jumps over the lazy dog"),
             0x22620404u);
}

TEST_CASE(crc32c_update_matches_one_shot) {
    const std::string text = "activity-log-crc32c-check";
    const uint8_t* data =
        reinterpret_cast<const uint8_t*>(text.data());
    const uint32_t one_shot = drbdal::crc32c(data, text.size());
    uint32_t crc = drbdal::crc32c(data, 7u);
    crc = drbdal::crc32cUpdate(crc ^ 0xFFFFFFFFu, data + 7u,
                               text.size() - 7u);
    crc ^= 0xFFFFFFFFu;
    CHECK_EQ(crc, one_shot);
}
