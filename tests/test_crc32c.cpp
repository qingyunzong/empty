#include <array>
#include <cstdint>
#include <cstring>
#include <vector>

#include "metacsum/crc32c.hpp"
#include "metacsum/endian.hpp"
#include "metacsum/types.hpp"
#include "test_framework.hpp"

using namespace metacsum;

namespace {

// Independent bit-wise reference implementation of Castagnoli CRC32C.
std::uint32_t reference_crc32c(const std::uint8_t* data,
                               std::size_t len) {
    std::uint32_t crc = CRC32C_INIT;
    for (std::size_t i = 0; i < len; ++i) {
        crc ^= static_cast<std::uint32_t>(data[i]);
        for (int bit = 0; bit < 8; ++bit) {
            const std::uint32_t mask = 0u - (crc & 1u);
            crc = (crc >> 1) ^ (CRC32C_POLY & mask);
        }
    }
    return crc ^ CRC32C_INIT;
}

}  // namespace

TEST_SUITE(crc_known_vectors) {
    CHECK_EQ(crc32c(nullptr, 0), 0u);

    const std::uint8_t digits[] = {'1', '2', '3', '4', '5',
                                   '6', '7', '8', '9'};
    CHECK_EQ(crc32c(digits, sizeof(digits)), 0xE3069283u);

    std::uint8_t zeros[32] = {};
    CHECK_EQ(crc32c(zeros, sizeof(zeros)), 0x8A9136AAu);

    const std::uint8_t seq[] = {0x00, 0x01, 0x02, 0x03, 0x04, 0x05,
                                0x06, 0x07, 0x08, 0x09, 0x0A, 0x0B,
                                0x0C, 0x0D, 0x0E, 0x0F};
    CHECK_EQ(crc32c(seq, sizeof(seq)), 0xD9C908EBu);
}

TEST_SUITE(crc_matches_reference) {
    std::vector<std::uint8_t> buffer(2000);
    std::uint8_t fill = 0;
    for (auto& byte : buffer) {
        byte = fill++;
    }
    for (std::size_t len = 0; len <= buffer.size(); ++len) {
        CHECK_EQ(crc32c(buffer.data(), len),
                 reference_crc32c(buffer.data(), len));
    }
}

TEST_SUITE(crc_incremental_equals_oneshot) {
    std::vector<std::uint8_t> buffer(512);
    std::uint8_t fill = 0x5A;
    for (auto& byte : buffer) {
        byte = fill;
        fill = static_cast<std::uint8_t>(fill * 31u + 7u);
    }
    const std::uint32_t one_shot = crc32c(buffer.data(), buffer.size());

    std::uint32_t state = CRC32C_INIT;
    state = crc32c_feed(state, buffer.data(), 100);
    state = crc32c_feed(state, buffer.data() + 100, 312);
    state = crc32c_feed(state, buffer.data() + 412, 100);
    CHECK_EQ(state ^ CRC32C_INIT, one_shot);
}

TEST_SUITE(crc_seed_chain_and_le32) {
    std::array<std::uint8_t, UUID_SIZE> uuid{};
    for (std::size_t i = 0; i < uuid.size(); ++i) {
        uuid[i] = static_cast<std::uint8_t>(0xA0u + i);
    }
    const std::uint32_t seed = crc32c_seed_from_uuid(uuid.data());

    // Seed equals the raw (non-finalized) CRC state over the UUID.
    std::uint32_t expected_state =
        crc32c_feed(CRC32C_INIT, uuid.data(), uuid.size());
    CHECK_EQ(seed, expected_state);

    // feed_le32 must use the fixed little-endian byte image.
    std::uint8_t le_bytes[4];
    store_le32(le_bytes, 0xDEADBEEFu);
    CHECK_EQ(crc32c_feed_le32(seed, 0xDEADBEEFu),
             crc32c_feed(seed, le_bytes, sizeof(le_bytes)));

    // Distinct identities produce distinct chained checksums.
    const std::uint32_t chain_a =
        crc32c_feed_le32(crc32c_feed_le32(seed, 7u), 1u);
    const std::uint32_t chain_b =
        crc32c_feed_le32(crc32c_feed_le32(seed, 7u), 2u);
    CHECK(chain_a != chain_b);
}
