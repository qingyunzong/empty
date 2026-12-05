#include "dm_integrity/layout.hpp"

#include <algorithm>
#include <cstring>

#include "dm_integrity/block_device.hpp"
#include "dm_integrity/checksum.hpp"
#include "dm_integrity/endian.hpp"

namespace dm_integrity {

uint64_t compute_metadata_sectors(const LayoutConfig& config) {
    const uint64_t tag_bytes = config.interleave_sectors * static_cast<uint64_t>(config.tag_size);
    const uint64_t sector_size = static_cast<uint64_t>(config.sector_size);
    return (tag_bytes + sector_size - 1u) / sector_size;
}

uint32_t compute_slot_sectors(const LayoutConfig& config) {
    const uint64_t entry_bytes =
        static_cast<uint64_t>(kJournalEntryHeaderSize) + config.tag_size + config.sector_size;
    const uint64_t segment_bytes =
        static_cast<uint64_t>(kJournalSegmentHeaderSize) +
        static_cast<uint64_t>(config.max_batch_sectors) * entry_bytes;
    const uint64_t sector_size = static_cast<uint64_t>(config.sector_size);
    uint64_t sectors = (segment_bytes + sector_size - 1u) / sector_size;
    if (sectors < 1u) {
        sectors = 1;
    }
    return static_cast<uint32_t>(sectors);
}

bool validate_layout_config(const LayoutConfig& config, std::string& error) {
    if (config.sector_size < 64 || config.sector_size > (1u << 20)) {
        error = "sector_size must be in [64, 1048576]";
        return false;
    }
    if ((config.sector_size & (config.sector_size - 1u)) != 0) {
        error = "sector_size must be a power of two";
        return false;
    }
    if (config.interleave_sectors == 0 || config.interleave_sectors > (1ULL << 40)) {
        error = "interleave_sectors out of range";
        return false;
    }
    if (config.tag_size == 0 || config.tag_size > 4096u) {
        error = "tag_size must be in [1, 4096]";
        return false;
    }
    if (config.journal_slots == 0 || config.journal_slots > 4096u) {
        error = "journal_slots must be in [1, 4096]";
        return false;
    }
    if (config.max_batch_sectors == 0 || config.max_batch_sectors > 256u) {
        error = "max_batch_sectors must be in [1, 256]";
        return false;
    }
    if (config.superblock_sectors == 0 || config.superblock_sectors > 16u) {
        error = "superblock_sectors out of range";
        return false;
    }
    // Arithmetic overflow guards for the products used by the geometry.
    if (config.interleave_sectors > UINT64_MAX / static_cast<uint64_t>(config.tag_size)) {
        error = "interleave_sectors * tag_size overflows";
        return false;
    }
    const uint64_t entry_bytes =
        static_cast<uint64_t>(kJournalEntryHeaderSize) + config.tag_size + config.sector_size;
    if (static_cast<uint64_t>(config.max_batch_sectors) > UINT64_MAX / entry_bytes) {
        error = "max_batch * entry_bytes overflows";
        return false;
    }
    return true;
}

bool build_layout_geometry(const LayoutConfig& config, uint64_t device_sectors,
                           LayoutGeometry& geometry, std::string& error) {
    if (!validate_layout_config(config, error)) {
        return false;
    }

    LayoutGeometry geo;
    geo.config = config;
    geo.device_sector_count = device_sectors;
    geo.superblock_sectors = config.superblock_sectors;
    geo.journal_base_sector = geo.superblock_sectors;
    geo.slot_sectors = compute_slot_sectors(config);
    geo.journal_sectors =
        static_cast<uint64_t>(config.journal_slots) * static_cast<uint64_t>(geo.slot_sectors);
    geo.interleave_base_sector = geo.journal_base_sector + geo.journal_sectors;
    geo.metadata_sectors = compute_metadata_sectors(config);
    geo.section_stride_sectors = geo.metadata_sectors + config.interleave_sectors;

    if (device_sectors < geo.interleave_base_sector) {
        error = "device too small for superblock + journal region";
        return false;
    }
    const uint64_t available = device_sectors - geo.interleave_base_sector;
    geo.interleave_count = available / geo.section_stride_sectors;
    if (geo.interleave_count == 0) {
        error = "device too small for at least one interleave section";
        return false;
    }
    geo.logical_sector_count = geo.interleave_count * config.interleave_sectors;
    geo.usable_device_sectors =
        geo.interleave_base_sector + geo.interleave_count * geo.section_stride_sectors;

    geometry = geo;
    return true;
}

uint64_t required_device_sectors_for_logical(const LayoutConfig& config,
                                             uint64_t logical_sectors) {
    const uint64_t interleave = config.interleave_sectors;
    uint64_t sections = (logical_sectors + interleave - 1u) / interleave;
    if (sections == 0) {
        sections = 1;
    }
    const uint64_t journal_sectors =
        static_cast<uint64_t>(config.journal_slots) * static_cast<uint64_t>(compute_slot_sectors(config));
    const uint64_t stride = compute_metadata_sectors(config) + interleave;
    return static_cast<uint64_t>(config.superblock_sectors) + journal_sectors + sections * stride;
}

uint64_t LayoutGeometry::data_physical_sector(uint64_t logical_sector) const {
    const uint64_t section = section_index(logical_sector);
    const uint64_t within = within_section(logical_sector);
    // Metadata block comes first in the section, then the data block.
    return section_metadata_base_sector(section) + metadata_sectors + within;
}

uint64_t LayoutGeometry::tag_byte_offset(uint64_t logical_sector) const {
    const uint64_t section = section_index(logical_sector);
    const uint64_t within = within_section(logical_sector);
    const uint64_t metadata_base_byte =
        section_metadata_base_sector(section) * static_cast<uint64_t>(config.sector_size);
    return metadata_base_byte + within * static_cast<uint64_t>(config.tag_size);
}

void LayoutGeometry::tag_sector_location(uint64_t logical_sector, uint64_t& first_sector,
                                         uint32_t& offset_in_first_sector,
                                         uint32_t& sectors_spanned) const {
    const uint64_t byte_offset = tag_byte_offset(logical_sector);
    const uint64_t sector_size = static_cast<uint64_t>(config.sector_size);
    first_sector = byte_offset / sector_size;
    const uint64_t in_sector = byte_offset % sector_size;
    offset_in_first_sector = static_cast<uint32_t>(in_sector);
    const uint64_t end_offset = byte_offset + static_cast<uint64_t>(config.tag_size) - 1u;
    const uint64_t last_sector = end_offset / sector_size;
    sectors_spanned = static_cast<uint32_t>(last_sector - first_sector + 1u);
}

namespace {

constexpr size_t kSbOffMagic = 0;
constexpr size_t kSbOffVersion = 4;
constexpr size_t kSbOffHeaderSize = 6;
constexpr size_t kSbOffSectorSize = 8;
constexpr size_t kSbOffTagSize = 12;
constexpr size_t kSbOffJournalSlots = 16;
constexpr size_t kSbOffMaxBatch = 20;
constexpr size_t kSbOffSlotSectors = 24;
constexpr size_t kSbOffSuperblockSectors = 28;
constexpr size_t kSbOffInterleave = 32;
constexpr size_t kSbOffMetadataSectors = 40;
constexpr size_t kSbOffLogicalCount = 48;
constexpr size_t kSbOffDeviceCount = 56;
constexpr size_t kSbOffInitialCommit = 64;

}  // namespace

bool write_superblock(IBlockDevice& device, const LayoutGeometry& geometry, std::string& error) {
    std::vector<uint8_t> image(kSuperblockImageSize, 0);
    put_le32(image.data() + kSbOffMagic, kSuperblockMagic);
    put_le16(image.data() + kSbOffVersion, kSuperblockVersion);
    put_le16(image.data() + kSbOffHeaderSize, static_cast<uint16_t>(kSuperblockImageSize));
    put_le32(image.data() + kSbOffSectorSize, geometry.config.sector_size);
    put_le32(image.data() + kSbOffTagSize, geometry.config.tag_size);
    put_le32(image.data() + kSbOffJournalSlots, geometry.config.journal_slots);
    put_le32(image.data() + kSbOffMaxBatch, geometry.config.max_batch_sectors);
    put_le32(image.data() + kSbOffSlotSectors, geometry.slot_sectors);
    put_le32(image.data() + kSbOffSuperblockSectors, geometry.config.superblock_sectors);
    put_le64(image.data() + kSbOffInterleave, geometry.config.interleave_sectors);
    put_le64(image.data() + kSbOffMetadataSectors, geometry.metadata_sectors);
    put_le64(image.data() + kSbOffLogicalCount, geometry.logical_sector_count);
    put_le64(image.data() + kSbOffDeviceCount, geometry.device_sector_count);
    put_le64(image.data() + kSbOffInitialCommit, geometry.config.initial_commit_id);

    uint32_t crc = crc32c(image.data(), kSuperblockCrcOffset);
    put_le32(image.data() + kSuperblockCrcOffset, crc);

    if (!write_byte_range(device, 0, image.data(), image.size())) {
        error = "failed to write superblock";
        return false;
    }
    return true;
}

bool read_superblock(IBlockDevice& device, LayoutConfig& config, LayoutGeometry& geometry,
                     std::string& error) {
    std::vector<uint8_t> image(kSuperblockImageSize, 0);
    if (!read_byte_range(device, 0, image.data(), image.size())) {
        error = "failed to read superblock";
        return false;
    }
    if (get_le32(image.data() + kSbOffMagic) != kSuperblockMagic) {
        error = "bad superblock magic (device not formatted)";
        return false;
    }
    if (get_le16(image.data() + kSbOffVersion) != kSuperblockVersion) {
        error = "unsupported superblock version";
        return false;
    }
    uint32_t stored_crc = get_le32(image.data() + kSuperblockCrcOffset);
    uint32_t computed_crc = crc32c(image.data(), kSuperblockCrcOffset);
    if (stored_crc != computed_crc) {
        error = "superblock checksum mismatch";
        return false;
    }

    LayoutConfig config_from_disk;
    config_from_disk.sector_size = get_le32(image.data() + kSbOffSectorSize);
    config_from_disk.tag_size = get_le32(image.data() + kSbOffTagSize);
    config_from_disk.journal_slots = get_le32(image.data() + kSbOffJournalSlots);
    config_from_disk.max_batch_sectors = get_le32(image.data() + kSbOffMaxBatch);
    config_from_disk.superblock_sectors = get_le32(image.data() + kSbOffSuperblockSectors);
    config_from_disk.interleave_sectors = get_le64(image.data() + kSbOffInterleave);
    config_from_disk.initial_commit_id = get_le64(image.data() + kSbOffInitialCommit);

    if (config_from_disk.sector_size != device.sector_size()) {
        error = "superblock sector size does not match backing device";
        return false;
    }

    LayoutGeometry geo;
    if (!build_layout_geometry(config_from_disk, device.sector_count(), geo, error)) {
        return false;
    }

    if (geo.slot_sectors != get_le32(image.data() + kSbOffSlotSectors) ||
        geo.metadata_sectors != get_le64(image.data() + kSbOffMetadataSectors) ||
        geo.logical_sector_count != get_le64(image.data() + kSbOffLogicalCount)) {
        error = "superblock geometry inconsistent with computed layout";
        return false;
    }
    if (get_le64(image.data() + kSbOffDeviceCount) != device.sector_count()) {
        error = "superblock device size does not match backing device";
        return false;
    }

    config = config_from_disk;
    geometry = geo;
    return true;
}

}  // namespace dm_integrity
