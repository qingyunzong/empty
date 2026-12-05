#include "dm_integrity/tags.hpp"

#include <stdexcept>

#include "dm_integrity/checksum.hpp"
#include "dm_integrity/endian.hpp"
#include "dm_integrity/sha256.hpp"

namespace dm_integrity {

std::vector<uint8_t> ITagCalculator::compute_vector(const uint8_t* sector_data,
                                                    uint32_t sector_size) const {
    std::vector<uint8_t> tag(tag_size(), 0);
    compute(sector_data, sector_size, tag.data());
    return tag;
}

void Crc32cTagCalculator::compute(const uint8_t* sector_data, uint32_t sector_size,
                                  uint8_t* tag_out) const {
    uint32_t crc = crc32c(sector_data, static_cast<size_t>(sector_size));
    put_le32(tag_out, crc);
}

HmacSha256TagCalculator::HmacSha256TagCalculator(std::vector<uint8_t> key,
                                               uint32_t truncate_bytes)
    : key_(std::move(key)), truncate_bytes_(truncate_bytes) {
    if (truncate_bytes_ == 0 || truncate_bytes_ > Sha256::kDigestSize) {
        throw std::invalid_argument("HMAC-SHA256 tag truncation must be in [1,32] bytes");
    }
}

void HmacSha256TagCalculator::compute(const uint8_t* sector_data, uint32_t sector_size,
                                       uint8_t* tag_out) const {
    auto mac = hmac_sha256(key_.data(), key_.size(), sector_data,
                          static_cast<size_t>(sector_size));
    for (uint32_t i = 0; i < truncate_bytes_; ++i) {
        tag_out[i] = mac[static_cast<size_t>(i)];
    }
}

std::unique_ptr<ITagCalculator> make_tag_calculator(const std::string& name, uint32_t tag_size,
                                                   const std::vector<uint8_t>& hmac_key) {
    if (name == "crc32c") {
        if (tag_size != 4) {
            return nullptr;
        }
        return std::make_unique<Crc32cTagCalculator>();
    }
    if (name == "hmac-sha256" || name == "hmac-sha256-truncated") {
        if (tag_size == 0 || tag_size > Sha256::kDigestSize) {
            return nullptr;
        }
        std::vector<uint8_t> key = hmac_key;
        if (key.empty()) {
            key.assign({0x64, 0x6d, 0x2d, 0x69, 0x6e, 0x74, 0x65, 0x67,
                        0x72, 0x69, 0x74, 0x79, 0x2d, 0x74, 0x65, 0x73});
        }
        return std::make_unique<HmacSha256TagCalculator>(std::move(key), tag_size);
    }
    return nullptr;
}

}  // namespace dm_integrity
