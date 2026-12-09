#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>

namespace ps {

class Crc32 {
public:
    Crc32() : state_(0xFFFFFFFFU) {}

    explicit Crc32(std::uint32_t initial) : state_(initial ^ 0xFFFFFFFFU) {}

    void update(std::span<const std::uint8_t> bytes) {
        for (std::uint8_t byte : bytes) {
            state_ = table_[(state_ ^ byte) & 0xFFU] ^ (state_ >> 8);
        }
    }

    void update(const void* data, std::size_t size) {
        update(std::span<const std::uint8_t>(static_cast<const std::uint8_t*>(data), size));
    }

    [[nodiscard]] std::uint32_t finalize() const { return state_ ^ 0xFFFFFFFFU; }

    static std::uint32_t checksum(std::span<const std::uint8_t> bytes) {
        Crc32 crc;
        crc.update(bytes);
        return crc.finalize();
    }

private:
    static constexpr std::array<std::uint32_t, 256> make_table() {
        std::array<std::uint32_t, 256> table{};
        for (std::uint32_t i = 0; i < 256; ++i) {
            std::uint32_t value = i;
            for (int bit = 0; bit < 8; ++bit) {
                value = (value & 1U) != 0 ? 0xEDB88320U ^ (value >> 1) : value >> 1;
            }
            table[i] = value;
        }
        return table;
    }

    static inline const std::array<std::uint32_t, 256> table_ = make_table();
    std::uint32_t state_;
};

[[nodiscard]] inline std::uint32_t crc32(std::span<const std::uint8_t> bytes) {
    return Crc32::checksum(bytes);
}

} // namespace ps
