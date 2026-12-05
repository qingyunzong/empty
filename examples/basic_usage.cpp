// Minimal embeddable usage of the dm_integrity mapping + journal library.
// Builds the in-memory backend, formats a device, writes a batch, verifies
// reads, injects a silent bit flip and reports the precise LBA/tag diff.

#include <cstdint>
#include <cstdio>
#include <memory>
#include <string>
#include <vector>

#include "dm_integrity/integrity_device.hpp"
#include "dm_integrity/layout.hpp"
#include "dm_integrity/tags.hpp"
#include "dm_integrity/util.hpp"

int main() {
    using namespace dm_integrity;

    LayoutConfig config;
    config.sector_size = 512;
    config.interleave_sectors = 16;
    config.tag_size = 4;  // CRC32C tags
    config.journal_slots = 4;
    config.max_batch_sectors = 4;

    const uint64_t logical_sectors = 64;
    uint64_t device_sectors =
        required_device_sectors_for_logical(config, logical_sectors);
    auto device = std::make_shared<MemoryBlockDevice>(device_sectors, config.sector_size);

    std::string error;
    auto integrity = IntegrityDevice::format(
        device, config, std::make_unique<Crc32cTagCalculator>(), error);
    if (!integrity) {
        std::fprintf(stderr, "format failed: %s\n", error.c_str());
        return 1;
    }

    std::vector<uint8_t> sector(config.sector_size);
    for (uint32_t i = 0; i < config.sector_size; ++i) {
        sector[i] = static_cast<uint8_t>(i & 0xffu);
    }

    constexpr uint64_t lba = 7;
    WriteReport write = integrity->write_sectors(lba, sector.data(), sector.size());
    if (!write.ok) {
        std::fprintf(stderr, "write failed: %s\n", write.error.c_str());
        return 1;
    }
    std::printf("wrote logical sector %llu as commit %llu\n",
                static_cast<unsigned long long>(lba),
                static_cast<unsigned long long>(write.commit_id));

    std::vector<uint8_t> read_back;
    ReadReport good = integrity->read_sectors(lba, 1, read_back);
    std::printf("verified read: %s, sectors=%llu\n", good.ok() ? "OK" : "CORRUPT",
                static_cast<unsigned long long>(good.sectors_checked));

    // Inject a silent physical bit flip in the data sector.
    uint64_t physical = integrity->geometry().data_physical_sector(lba);
    device->flip_bit(physical * config.sector_size + 128, 4);

    ReadReport bad = integrity->read_sectors(lba, 1, read_back);
    if (bad.status != ReadStatus::Corruption || bad.corruptions.size() != 1) {
        std::fprintf(stderr, "expected one corruption event\n");
        return 1;
    }
    const CorruptionEvent& event = bad.corruptions[0];
    std::printf("bit rot detected at logical LBA %llu\n",
                static_cast<unsigned long long>(event.logical_sector));
    std::printf("  expected(stored) tag: %s\n", hex_encode(event.stored_tag).c_str());
    std::printf("  actual(computed) tag: %s\n", hex_encode(event.computed_tag).c_str());
    std::printf("  differing tag bytes : %s\n", event.diff_hex().c_str());

    return 0;
}
