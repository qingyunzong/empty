#pragma once

#include "vmig/types.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace vmig {

class Sha256 {
public:
    Sha256();

    void update(const std::uint8_t* data, std::size_t length);
    void update(const std::vector<std::uint8_t>& data);
    void finalize(std::array<std::uint8_t, kSha256DigestSize>& digest);

    static std::array<std::uint8_t, kSha256DigestSize> hash(
        const std::uint8_t* data, std::size_t length);
    static std::array<std::uint8_t, kSha256DigestSize> hash(
        const std::vector<std::uint8_t>& data);
    static std::array<std::uint8_t, kSha256DigestSize> hashString(const std::string& text);

private:
    void transform(const std::uint8_t block[64]);

    std::array<std::uint32_t, 8> state_{};
    std::array<std::uint8_t, 64> buffer_{};
    std::size_t buffer_length_ = 0;
    std::uint64_t bit_length_ = 0;
    bool finalized_ = false;
};

} // namespace vmig
