#include "smq/metadata.hpp"

#include <array>
#include <cstring>

namespace smq {
namespace {

constexpr std::size_t kHeaderSize = 36;
constexpr std::size_t kEntrySize = 16;
constexpr std::size_t kCrcSize = 4;

void append_u16(std::vector<uint8_t> &out, uint16_t value) {
    out.push_back(static_cast<uint8_t>(value & 0xffU));
    out.push_back(static_cast<uint8_t>((value >> 8) & 0xffU));
}

void append_u32(std::vector<uint8_t> &out, uint32_t value) {
    out.push_back(static_cast<uint8_t>(value & 0xffU));
    out.push_back(static_cast<uint8_t>((value >> 8) & 0xffU));
    out.push_back(static_cast<uint8_t>((value >> 16) & 0xffU));
    out.push_back(static_cast<uint8_t>((value >> 24) & 0xffU));
}

void append_u64(std::vector<uint8_t> &out, uint64_t value) {
    for (std::size_t i = 0; i < 8; ++i) {
        out.push_back(static_cast<uint8_t>((value >> (8U * i)) & 0xffULL));
    }
}

uint16_t read_u16(const uint8_t *data) {
    return static_cast<uint16_t>(static_cast<uint16_t>(data[0]) |
                                 (static_cast<uint16_t>(data[1]) << 8));
}

uint32_t read_u32(const uint8_t *data) {
    return static_cast<uint32_t>(data[0]) |
           (static_cast<uint32_t>(data[1]) << 8) |
           (static_cast<uint32_t>(data[2]) << 16) |
           (static_cast<uint32_t>(data[3]) << 24);
}

uint64_t read_u64(const uint8_t *data) {
    uint64_t value = 0;
    for (std::size_t i = 0; i < 8; ++i) {
        value |= static_cast<uint64_t>(data[i]) << (8U * i);
    }
    return value;
}

} // namespace

uint32_t crc32_ieee(const uint8_t *data, std::size_t size) {
    static const std::array<uint32_t, 256> table = []() {
        std::array<uint32_t, 256> generated{};
        for (uint32_t i = 0; i < 256; ++i) {
            uint32_t crc = i;
            for (uint32_t bit = 0; bit < 8; ++bit) {
                crc = (crc & 1U) != 0 ? (0xedb88320U ^ (crc >> 1)) : (crc >> 1);
            }
            generated[i] = crc;
        }
        return generated;
    }();

    uint32_t crc = 0xffffffffU;
    for (std::size_t i = 0; i < size; ++i) {
        crc = table[(crc ^ static_cast<uint32_t>(data[i])) & 0xffU] ^ (crc >> 8);
    }
    return crc ^ 0xffffffffU;
}

std::vector<uint8_t> MetadataImage::encode() const {
    if (entries.size() > std::numeric_limits<uint32_t>::max()) {
        throw MetadataError("metadata entry count is too large");
    }

    std::vector<uint8_t> body;
    body.reserve(kHeaderSize + entries.size() * kEntrySize);
    append_u32(body, kMagic);
    append_u16(body, kVersion);
    append_u16(body, 0);
    append_u32(body, block_size);
    append_u32(body, cache_blocks);
    append_u64(body, device_blocks);
    append_u64(body, sequence);
    append_u32(body, static_cast<uint32_t>(entries.size()));

    for (const MetadataEntry &entry : entries) {
        append_u32(body, entry.slot);
        append_u64(body, entry.block);
        body.push_back(entry.flags);
        body.push_back(entry.priority_level);
        append_u16(body, entry.reserved);
    }

    const uint32_t checksum = crc32_ieee(body.data(), body.size());
    append_u32(body, checksum);
    return body;
}

MetadataImage MetadataImage::decode(const std::vector<uint8_t> &bytes) {
    if (bytes.size() < kHeaderSize + kCrcSize) {
        throw MetadataError("metadata image is too short");
    }

    const std::size_t crc_offset = bytes.size() - kCrcSize;
    const uint32_t stored_crc = read_u32(bytes.data() + crc_offset);
    const uint32_t actual_crc = crc32_ieee(bytes.data(), crc_offset);
    if (stored_crc != actual_crc) {
        throw MetadataError("metadata CRC mismatch");
    }

    const uint8_t *header = bytes.data();
    if (read_u32(header + 0) != kMagic) {
        throw MetadataError("metadata magic mismatch");
    }
    if (read_u16(header + 4) != kVersion) {
        throw MetadataError("unsupported metadata version");
    }

    MetadataImage image;
    image.block_size = read_u32(header + 8);
    image.cache_blocks = read_u32(header + 12);
    image.device_blocks = read_u64(header + 16);
    image.sequence = read_u64(header + 24);
    const uint32_t entry_count = read_u32(header + 32);

    if (image.block_size == 0 || image.cache_blocks == 0 || image.device_blocks == 0) {
        throw MetadataError("metadata geometry is invalid");
    }

    const uint64_t expected_size =
        static_cast<uint64_t>(kHeaderSize) +
        static_cast<uint64_t>(entry_count) * static_cast<uint64_t>(kEntrySize) +
        static_cast<uint64_t>(kCrcSize);
    if (bytes.size() != static_cast<std::size_t>(expected_size)) {
        throw MetadataError("metadata length does not match entry count");
    }
    if (entry_count > image.cache_blocks) {
        throw MetadataError("metadata has more entries than cache slots");
    }

    std::vector<bool> used_slots(image.cache_blocks, false);
    image.entries.reserve(entry_count);
    for (uint32_t i = 0; i < entry_count; ++i) {
        const uint8_t *record = bytes.data() + kHeaderSize + static_cast<std::size_t>(i) * kEntrySize;
        MetadataEntry entry;
        entry.slot = read_u32(record + 0);
        entry.block = read_u64(record + 4);
        entry.flags = record[12];
        entry.priority_level = record[13];
        entry.reserved = read_u16(record + 14);

        const uint8_t known_flags = kMetadataValid | kMetadataDirty | kMetadataMigrating;
        if (entry.slot >= image.cache_blocks || entry.block >= image.device_blocks ||
            (entry.flags & ~known_flags) != 0 || (entry.flags & kMetadataValid) == 0 ||
            entry.priority_level >= kQueueLevels) {
            throw MetadataError("metadata entry is invalid");
        }
        if (used_slots[entry.slot]) {
            throw MetadataError("metadata contains duplicate cache slot");
        }
        used_slots[entry.slot] = true;
        image.entries.push_back(entry);
    }

    return image;
}

} // namespace smq
