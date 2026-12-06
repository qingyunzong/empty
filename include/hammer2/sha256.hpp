#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace hammer2 {

using Sha256Digest = std::array<std::uint8_t, 32>;

class Sha256 {
public:
    Sha256();

    void update(const std::uint8_t* data, std::size_t size);
    void update(const std::vector<std::uint8_t>& data);
    Sha256Digest finish();

    static Sha256Digest hash(const std::uint8_t* data, std::size_t size);
    static Sha256Digest hash(const std::vector<std::uint8_t>& data);

private:
    void compress(const std::uint8_t* block);

    std::array<std::uint32_t, 8> state_{};
    std::array<std::uint8_t, 64> buffer_{};
    std::size_t buffer_length_ = 0;
    std::uint64_t total_length_ = 0;
};

Sha256Digest sha256(const std::uint8_t* data, std::size_t size);
Sha256Digest sha256(const std::vector<std::uint8_t>& data);
std::string to_hex(const Sha256Digest& digest);
bool constant_time_equal(const Sha256Digest& left, const Sha256Digest& right);

} // namespace hammer2
