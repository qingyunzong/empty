#include "lsfs/crc32c.hpp"

namespace lsfs {

namespace {

const std::uint32_t* crcTable() {
    static std::uint32_t table[256];
    static const bool initialized = [] {
        for (std::uint32_t i = 0; i < 256; ++i) {
            std::uint32_t c = i;
            for (int k = 0; k < 8; ++k) {
                c = (c & 1u) ? (0x82F63B78u ^ (c >> 1)) : (c >> 1);
            }
            table[i] = c;
        }
        return true;
    }();
    (void)initialized;
    return table;
}

}  // namespace

void Crc32C::update(std::uint8_t byte) {
    const std::uint32_t* table = crcTable();
    crc_ = table[(crc_ ^ byte) & 0xFFu] ^ (crc_ >> 8);
}

void Crc32C::update(const void* data, std::size_t len) {
    const auto* bytes = static_cast<const std::uint8_t*>(data);
    const std::uint32_t* table = crcTable();
    for (std::size_t i = 0; i < len; ++i) {
        crc_ = table[(crc_ ^ bytes[i]) & 0xFFu] ^ (crc_ >> 8);
    }
}

std::uint32_t Crc32C::compute(const void* data, std::size_t len) {
    Crc32C crc;
    crc.update(data, len);
    return crc.finalize();
}

std::uint32_t crc32c(const void* data, std::size_t len) {
    return Crc32C::compute(data, len);
}

std::uint32_t crc32c(const std::vector<std::uint8_t>& data) {
    return Crc32C::compute(data.data(), data.size());
}

}  // namespace lsfs
