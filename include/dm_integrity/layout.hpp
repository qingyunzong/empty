#pragma once

#include <cstdint>
#include <string>

namespace dm_integrity {

// Geometry configuration for the interleaved dm-integrity style layout.
//
// Physical sector map (sector indices are 0-based, sector size =
// config.sector_size bytes):
//
//   [0, superblock_sectors)                         superblock
//   [sb_end, sb_end + journal_sectors)               ring journal slots
//   [interleave_base, device_end)                   interleave sections:
//       section k:
//         [meta_base, meta_base + metadata_sectors) tag packing area
//         [meta_base + metadata_sectors,
//          meta_base + stride)                     data block
//
// Logical sector L lives in section L / interleave_sectors at within-section
// index L % interleave_sectors. Its data sector is the data block offset
// `within`, and its tag is packed contiguously at
//   tag_byte = section_meta_base_bytes + within * tag_size
// which may cross metadata sector boundaries for tag lengths that do not
// divide the sector size.
struct LayoutConfig {
    uint32_t sector_size = 512;            // physical/logical sector bytes
    uint64_t interleave_sectors = 64;       // data sectors per interleave section
    uint32_t tag_size = 4;                  // tag bytes per logical sector
    uint32_t journal_slots = 8;             // fixed ring segment slots
    uint32_t max_batch_sectors = 8;         // max sectors per committed segment
    uint64_t initial_commit_id = 1;        // first commit id for a fresh journal
    uint32_t superblock_sectors = 1;
};

// Journal wire header sizes. The geometry layer uses them to auto-size fixed
// ring slots so a maximum-batch segment always fits.
constexpr uint32_t kJournalSegmentHeaderSize = 64;
constexpr uint32_t kJournalEntryHeaderSize = 32;

struct LayoutGeometry {
    LayoutConfig config;

    uint64_t device_sector_count = 0;       // actual backing device size
    uint64_t superblock_sectors = 1;
    uint64_t journal_base_sector = 1;
    uint32_t slot_sectors = 0;              // sectors per ring slot
    uint64_t journal_sectors = 0;
    uint64_t interleave_base_sector = 0;
    uint64_t metadata_sectors = 0;           // tag table sectors per section
    uint64_t section_stride_sectors = 0;     // metadata + data per section
    uint64_t interleave_count = 0;
    uint64_t logical_sector_count = 0;
    uint64_t usable_device_sectors = 0;

    uint32_t journal_slot_count() const { return config.journal_slots; }
    uint64_t journal_slot_bytes() const {
        return static_cast<uint64_t>(slot_sectors) * config.sector_size;
    }

    uint64_t section_index(uint64_t logical_sector) const {
        return logical_sector / config.interleave_sectors;
    }
    uint64_t within_section(uint64_t logical_sector) const {
        return logical_sector % config.interleave_sectors;
    }

    uint64_t section_metadata_base_sector(uint64_t section) const {
        return interleave_base_sector + section * section_stride_sectors;
    }

    // Physical sector holding the data of logical sector `logical_sector`.
    uint64_t data_physical_sector(uint64_t logical_sector) const;

    // Absolute byte offset of the first tag byte on the backing device.
    uint64_t tag_byte_offset(uint64_t logical_sector) const;

    // Location of the packed tag: first metadata sector, offset inside it and
    // number of sector spans the tag touches (>= 1; >1 means straddling).
    void tag_sector_location(uint64_t logical_sector, uint64_t& first_sector,
                             uint32_t& offset_in_first_sector,
                             uint32_t& sectors_spanned) const;

    uint64_t journal_slot_byte_offset(uint32_t slot) const {
        return journal_base_sector * config.sector_size +
               static_cast<uint64_t>(slot) * journal_slot_bytes();
    }

    bool logical_range_valid(uint64_t lba, uint32_t count) const {
        if (count == 0) return false;
        if (lba > logical_sector_count) return false;
        return static_cast<uint64_t>(count) <= logical_sector_count - lba;
    }
};

// Validates configuration ranges and arithmetic bounds.
bool validate_layout_config(const LayoutConfig& config, std::string& error);

// Computes the full geometry for a backing device with `device_sectors`
// sectors. Returns false (with error) when the configuration cannot fit.
bool build_layout_geometry(const LayoutConfig& config, uint64_t device_sectors,
                           LayoutGeometry& geometry, std::string& error);

// Minimum backing device sectors needed to address `logical_sectors` logical
// sectors (rounded up to whole interleave sections).
uint64_t required_device_sectors_for_logical(const LayoutConfig& config,
                                             uint64_t logical_sectors);

// Number of sectors occupied by one fixed journal slot (auto-sized to hold a
// maximum-batch segment).
uint32_t compute_slot_sectors(const LayoutConfig& config);
uint64_t compute_metadata_sectors(const LayoutConfig& config);

// On-media superblock (first device sector). The image is 128 bytes; a
// CRC32C covers the first 120 bytes and is stored at offset 120.
constexpr uint32_t kSuperblockMagic = 0x47494d44u;  // on-disk bytes 'D','M','I','G'
constexpr uint16_t kSuperblockVersion = 1;
constexpr size_t kSuperblockImageSize = 128;
constexpr size_t kSuperblockCrcOffset = 120;

struct IBlockDevice;

bool write_superblock(IBlockDevice& device, const LayoutGeometry& geometry, std::string& error);
bool read_superblock(IBlockDevice& device, LayoutConfig& config, LayoutGeometry& geometry,
                     std::string& error);

}  // namespace dm_integrity
