#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

namespace lsfs {

// CRC-32C (Castagnoli), reflected polynomial 0x82F63B78.
// The check value of the ASCII string "123456789" is 0xE3069283.
class Crc32C {
public:
    Crc32C() = default;

    void update(const void* data, std::size_t len);
    void update(std::uint8_t byte);
    std::uint32_t finalize() const { return crc_ ^ 0xFFFFFFFFu; }

    static std::uint32_t compute(const void* data, std::size_t len);
    static std::uint32_t compute(const std::vector<std::uint8_t>& data) {
        return compute(data.data(), data.size());
    }

private:
    std::uint32_t crc_ = 0xFFFFFFFFu;
};

std::uint32_t crc32c(const void* data, std::size_t len);
std::uint32_t crc32c(const std::vector<std::uint8_t>& data);

}  // namespace lsfs
