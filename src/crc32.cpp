#include "manifest_kernel/crc32.hpp"

#include <array>
#include <fcntl.h>
#include <unistd.h>

#include "manifest_kernel/error.hpp"

namespace mk {

namespace {

std::array<std::uint32_t, 256> make_crc_table() {
    std::array<std::uint32_t, 256> table{};
    for (std::uint32_t index = 0; index < 256; ++index) {
        std::uint32_t value = index;
        for (int bit = 0; bit < 8; ++bit) {
            value = (value & 1U) != 0 ? (0xEDB88320U ^ (value >> 1)) : (value >> 1);
        }
        table[index] = value;
    }
    return table;
}

const std::array<std::uint32_t, 256> kCrcTable = make_crc_table();

std::uint32_t crc32_update(std::uint32_t crc, const std::uint8_t* data, std::size_t size) {
    for (std::size_t index = 0; index < size; ++index) {
        crc = kCrcTable[(crc ^ data[index]) & 0xffU] ^ (crc >> 8);
    }
    return crc;
}

}  // namespace

std::uint32_t crc32_ieee(const void* data, std::size_t size) {
    const auto* bytes = static_cast<const std::uint8_t*>(data);
    return crc32_update(0xffffffffU, bytes, size) ^ 0xffffffffU;
}

std::uint32_t crc32_ieee(std::span<const std::uint8_t> data) {
    return crc32_ieee(data.data(), data.size());
}

std::uint32_t crc32_file(const std::filesystem::path& path) {
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        throw make_io_error("open checksum file " + path.string(), errno);
    }

    std::uint32_t crc = 0xffffffffU;
    std::array<std::uint8_t, 64 * 1024> buffer{};
    while (true) {
        const ssize_t read_count = ::read(fd, buffer.data(), buffer.size());
        if (read_count < 0) {
            if (errno == EINTR) continue;
            const int saved_errno = errno;
            ::close(fd);
            throw make_io_error("read checksum file " + path.string(), saved_errno);
        }
        if (read_count == 0) break;
        crc = crc32_update(crc, buffer.data(), static_cast<std::size_t>(read_count));
    }
    if (::close(fd) != 0) {
        throw make_io_error("close checksum file " + path.string(), errno);
    }
    return crc ^ 0xffffffffU;
}

}  // namespace mk
