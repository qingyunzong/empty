#pragma once

#include <cstdint>
#include <memory>
#include <vector>

#include "dm_integrity/block_device.hpp"
#include "dm_integrity/integrity_device.hpp"
#include "dm_integrity/layout.hpp"
#include "dm_integrity/tags.hpp"

namespace dmi_test {

using dm_integrity::Crc32cTagCalculator;
using dm_integrity::HmacSha256TagCalculator;
using dm_integrity::ITagCalculator;
using dm_integrity::LayoutConfig;
using dm_integrity::LayoutGeometry;
using dm_integrity::JournalEntry;
using dm_integrity::MemoryBlockDevice;

inline LayoutConfig make_config(uint32_t tag_size = 4, uint64_t interleave_sectors = 8,
                                uint32_t journal_slots = 4, uint32_t max_batch = 4,
                                uint32_t sector_size = 512) {
    LayoutConfig config;
    config.sector_size = sector_size;
    config.interleave_sectors = interleave_sectors;
    config.tag_size = tag_size;
    config.journal_slots = journal_slots;
    config.max_batch_sectors = max_batch;
    return config;
}

inline std::shared_ptr<MemoryBlockDevice> make_memory_device(const LayoutConfig& config,
                                                            uint64_t logical_sectors) {
    uint64_t sectors = dm_integrity::required_device_sectors_for_logical(config, logical_sectors);
    return std::make_shared<MemoryBlockDevice>(sectors, config.sector_size);
}

inline std::shared_ptr<MemoryBlockDevice> make_memory_device_fixed(uint64_t sector_count,
                                                                   uint32_t sector_size = 512) {
    return std::make_shared<MemoryBlockDevice>(sector_count, sector_size);
}

inline std::vector<uint8_t> make_sector_pattern(uint32_t sector_size, uint8_t seed) {
    std::vector<uint8_t> data(sector_size);
    for (uint32_t i = 0; i < sector_size; ++i) {
        data[i] = static_cast<uint8_t>(static_cast<unsigned>(seed) +
                                       static_cast<unsigned>(i) * 13u +
                                       static_cast<unsigned>((i >> 6) & 0x3fu) * 5u);
    }
    return data;
}

inline JournalEntry make_entry(uint64_t logical_sector, const std::vector<uint8_t>& data,
                              const ITagCalculator& tags) {
    JournalEntry entry;
    entry.logical_sector = logical_sector;
    entry.data = data;
    entry.tag = tags.compute_vector(data.data(), static_cast<uint32_t>(data.size()));
    return entry;
}

inline std::unique_ptr<ITagCalculator> make_tags(uint32_t tag_size,
                                                   const std::vector<uint8_t>* hmac_key = nullptr) {
    if (tag_size == 4) {
        return std::make_unique<Crc32cTagCalculator>();
    }
    std::vector<uint8_t> key = hmac_key != nullptr ? *hmac_key
                                                   : std::vector<uint8_t>{0x6b, 0x65, 0x79, 0x21};
    return std::make_unique<HmacSha256TagCalculator>(std::move(key), tag_size);
}

}  // namespace dmi_test
