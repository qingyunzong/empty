#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace dm_integrity {

class Sha256 {
public:
    static constexpr size_t kDigestSize = 32;
    static constexpr size_t kBlockSize = 64;

    Sha256();
    void update(const uint8_t* data, size_t length);
    void finalize(uint8_t digest[kDigestSize]);

    static std::array<uint8_t, kDigestSize> hash(const uint8_t* data, size_t length);
    static std::array<uint8_t, kDigestSize> hash(const std::vector<uint8_t>& data);

private:
    void process_block(const uint8_t block[kBlockSize]);

    uint32_t state_[8];
    uint64_t bit_length_;
    uint8_t buffer_[kBlockSize];
    size_t buffer_length_;
};

// HMAC-SHA256 per RFC 2104. Returns the full 32-byte MAC.
std::array<uint8_t, Sha256::kDigestSize> hmac_sha256(const uint8_t* key, size_t key_length,
                                                     const uint8_t* message, size_t message_length);

std::array<uint8_t, Sha256::kDigestSize> hmac_sha256(const std::vector<uint8_t>& key,
                                                     const std::vector<uint8_t>& message);

}  // namespace dm_integrity
