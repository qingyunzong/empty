#include "test_helpers.hpp"

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <unistd.h>

namespace dmsnap_test {

std::uint8_t seedByte(std::uint64_t chunk, std::size_t position) {
    return static_cast<std::uint8_t>(
        (chunk * 0x9E3779B1u + position * 0x85u + 0x37u) & 0xFFu);
}

std::uint8_t writeByte(std::uint64_t chunk, std::size_t position) {
    return static_cast<std::uint8_t>(
        (chunk * 0x51u + position * 0x11u + 0xC3u) & 0xFFu);
}

void fillSeed(std::uint8_t* buffer, std::uint32_t chunk_size,
              std::uint64_t chunk) {
    for (std::size_t i = 0; i < chunk_size; ++i) {
        buffer[i] = seedByte(chunk, i);
    }
}

void fillWrite(std::uint8_t* buffer, std::uint32_t chunk_size,
               std::uint64_t chunk) {
    for (std::size_t i = 0; i < chunk_size; ++i) {
        buffer[i] = writeByte(chunk, i);
    }
}

bool bytesEqual(const std::uint8_t* a, const std::uint8_t* b,
                std::size_t length) {
    for (std::size_t i = 0; i < length; ++i) {
        if (a[i] != b[i]) {
            return false;
        }
    }
    return true;
}

bool chunkMatches(ByteDevice& device, std::uint64_t chunk,
                  std::uint32_t chunk_size, bool write_pattern) {
    std::vector<std::uint8_t> actual(chunk_size);
    device.readBytes(static_cast<std::size_t>(chunk) * chunk_size,
                     actual.data(), chunk_size);
    std::vector<std::uint8_t> expected(chunk_size);
    if (write_pattern) {
        fillWrite(expected.data(), chunk_size, chunk);
    } else {
        fillSeed(expected.data(), chunk_size, chunk);
    }
    return bytesEqual(actual.data(), expected.data(), chunk_size);
}

namespace {

std::atomic<unsigned long> g_temp_counter{0};

}  // namespace

TempDir::TempDir() {
    std::filesystem::path base;
    if (const char* tmpdir = std::getenv("TMPDIR"); tmpdir != nullptr &&
        tmpdir[0] != '\0') {
        base = std::filesystem::path(tmpdir);
    } else {
        base = std::filesystem::temp_directory_path();
    }
    std::error_code ec;
    std::filesystem::create_directories(base, ec);
    const auto stamp =
        std::chrono::steady_clock::now().time_since_epoch().count();
    root_ = base / ("dmsnap-test-" + std::to_string(static_cast<long>(getpid())) +
                    "-" + std::to_string(stamp) + "-" +
                    std::to_string(g_temp_counter.fetch_add(1)));
    std::filesystem::create_directories(root_, ec);
}

TempDir::~TempDir() {
    if (std::getenv("DMSNAP_KEEP_TMP") != nullptr) {
        return;
    }
    std::error_code ec;
    std::filesystem::remove_all(root_, ec);
}

std::filesystem::path TempDir::subdir(const std::string& name) const {
    auto path = root_ / name;
    std::error_code ec;
    std::filesystem::create_directories(path, ec);
    return path;
}

std::string TempDir::file(const std::string& name) const {
    return (root_ / name).string();
}

std::unique_ptr<MemoryByteDevice> makeSeededOrigin(
    std::uint64_t chunk_count, std::uint32_t chunk_size) {
    auto device =
        std::make_unique<MemoryByteDevice>(chunk_count * chunk_size);
    std::vector<std::uint8_t> block(chunk_size);
    for (std::uint64_t chunk = 0; chunk < chunk_count; ++chunk) {
        fillSeed(block.data(), chunk_size, chunk);
        device->writeBytes(static_cast<std::size_t>(chunk) * chunk_size,
                           block.data(), chunk_size);
    }
    return device;
}

std::size_t cowCapacityBytes(std::uint32_t chunk_size, std::uint32_t m,
                            std::size_t regions) {
    const std::size_t chunks = 1 + regions * (static_cast<std::size_t>(m) + 1);
    return chunks * chunk_size;
}

}  // namespace dmsnap_test
