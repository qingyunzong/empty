#include <cstring>
#include <string>
#include <vector>

#include "dm_integrity/checksum.hpp"
#include "dm_integrity/endian.hpp"
#include "dm_integrity/sha256.hpp"
#include "dm_integrity/tags.hpp"
#include "dm_integrity/util.hpp"

#include "test_framework.hpp"

namespace dmi_test {

static std::string sha256_hex(const std::string& input) {
    auto digest = dm_integrity::Sha256::hash(
        reinterpret_cast<const uint8_t*>(input.data()), input.size());
    return dm_integrity::hex_encode(digest.data(), digest.size());
}

static std::string hmac_hex(const std::vector<uint8_t>& key, const std::string& message) {
    auto mac = dm_integrity::hmac_sha256(
        key.data(), key.size(), reinterpret_cast<const uint8_t*>(message.data()), message.size());
    return dm_integrity::hex_encode(mac.data(), mac.size());
}

void run_crypto_suite() {
    section("crc32c known vectors");
    {
        const uint8_t empty[1] = {0};
        DMI_CHECK_EQ(dm_integrity::crc32c(nullptr, 0), 0x00000000u);
        DMI_CHECK_EQ(dm_integrity::crc32c(empty, 0), 0x00000000u);

        const std::string nine = "123456789";
        DMI_CHECK_EQ(dm_integrity::crc32c(reinterpret_cast<const uint8_t*>(nine.data()),
                                          nine.size()),
                     0xe3069283u);

        const std::string a = "a";
        DMI_CHECK_EQ(dm_integrity::crc32c(reinterpret_cast<const uint8_t*>(a.data()), a.size()),
                     0xc1d04330u);
    }

    section("sha256 known vectors");
    {
        DMI_CHECK_EQ(sha256_hex(""),
                     std::string("e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"));
        DMI_CHECK_EQ(sha256_hex("abc"),
                     std::string("ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"));
        const std::string long_input(1000000, 'a');
        DMI_CHECK_EQ(sha256_hex(long_input),
                     std::string("cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0"));
    }

    section("hmac-sha256 rfc4231 vectors");
    {
        std::vector<uint8_t> key(20, 0x0b);
        DMI_CHECK_EQ(hmac_hex(key, "Hi There"),
                     std::string("b0344c61d8db38535ca8afceaf0bf12b881dc200c9833da726e9376c2e32cff7"));

        std::vector<uint8_t> key2 = dm_integrity::hex_decode("4a656665");  // "Jefe"
        DMI_CHECK_EQ(hmac_hex(key2, "what do ya want for nothing?"),
                     std::string("5bdcc146bf60754e6a042426089575c75a003f089d2739839dec58b964ec3843"));
    }

    section("tag calculator wiring");
    {
        dm_integrity::Crc32cTagCalculator crc_tags;
        DMI_CHECK_EQ(crc_tags.tag_size(), 4u);
        const std::vector<uint8_t> sector(512, 0x5a);
        std::vector<uint8_t> tag = crc_tags.compute_vector(sector.data(),
                                                           static_cast<uint32_t>(sector.size()));
        DMI_CHECK_EQ(tag.size(), 4u);
        uint32_t expected = dm_integrity::crc32c(sector.data(), sector.size());
        DMI_CHECK_EQ(dm_integrity::get_le32(tag.data()), expected);

        dm_integrity::HmacSha256TagCalculator hmac_tags(std::vector<uint8_t>{1, 2, 3, 4}, 16);
        DMI_CHECK_EQ(hmac_tags.tag_size(), 16u);
        std::vector<uint8_t> htag = hmac_tags.compute_vector(sector.data(),
                                                             static_cast<uint32_t>(sector.size()));
        DMI_CHECK_EQ(htag.size(), 16u);
        auto full_mac = dm_integrity::hmac_sha256(std::vector<uint8_t>{1, 2, 3, 4}, sector);
        DMI_CHECK(std::memcmp(htag.data(), full_mac.data(), 16) == 0);

        auto factory_crc = dm_integrity::make_tag_calculator("crc32c", 4);
        DMI_CHECK(factory_crc != nullptr);
        auto factory_hmac = dm_integrity::make_tag_calculator("hmac-sha256", 32,
                                                              std::vector<uint8_t>{9, 9});
        DMI_CHECK(factory_hmac != nullptr);
        DMI_CHECK(factory_hmac->tag_size() == 32u);
        DMI_CHECK(dm_integrity::make_tag_calculator("crc32c", 8) == nullptr);
        DMI_CHECK(dm_integrity::make_tag_calculator("unknown", 4) == nullptr);
    }
}

}  // namespace dmi_test
