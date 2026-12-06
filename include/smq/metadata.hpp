#pragma once

#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <vector>

#include "smq/types.hpp"

namespace smq {

constexpr uint8_t kMetadataValid = 0x01U;
constexpr uint8_t kMetadataDirty = 0x02U;
constexpr uint8_t kMetadataMigrating = 0x04U;

struct MetadataEntry {
    uint32_t slot = 0;
    BlockId block = 0;
    uint8_t flags = kMetadataValid;
    uint8_t priority_level = 0;
    uint16_t reserved = 0;
};

struct MetadataImage {
    static constexpr uint32_t kMagic = 0x4d515153U;
    static constexpr uint16_t kVersion = 1;

    uint32_t block_size = 0;
    uint32_t cache_blocks = 0;
    uint64_t device_blocks = 0;
    uint64_t sequence = 0;
    std::vector<MetadataEntry> entries;

    std::vector<uint8_t> encode() const;
    static MetadataImage decode(const std::vector<uint8_t> &bytes);
};

uint32_t crc32_ieee(const uint8_t *data, std::size_t size);

class MetadataError : public std::runtime_error {
public:
    explicit MetadataError(const char *message) : std::runtime_error(message) {}
};

} // namespace smq
