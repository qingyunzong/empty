#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "dm_integrity/block_device.hpp"
#include "dm_integrity/journal.hpp"
#include "dm_integrity/layout.hpp"
#include "dm_integrity/tags.hpp"

namespace dm_integrity {

enum class ReadStatus {
    Ok,
    Corruption,       // one or more tag mismatches (silent bit rot / torn media)
    IoError,          // backing device failure
    InvalidArgument,  // range / size misuse
};

// Precise description of a detected integrity failure for one logical sector.
struct CorruptionEvent {
    uint64_t logical_sector = 0;

    // Tag bytes found in the interleaved metadata area (the persisted
    // reference tag; itself corrupted if the tag sector suffered bit rot).
    std::vector<uint8_t> stored_tag;

    // Tag recomputed from the data sector read from the data area.
    std::vector<uint8_t> computed_tag;

    // Byte indices (0..tag_size-1) where stored and computed tags differ.
    std::vector<uint32_t> differing_tag_bytes;

    bool tags_differ() const { return !differing_tag_bytes.empty(); }
    std::string diff_hex() const;
};

struct ReadReport {
    ReadStatus status = ReadStatus::Ok;
    uint64_t sectors_checked = 0;
    std::vector<CorruptionEvent> corruptions;
    std::string error;

    bool ok() const { return status == ReadStatus::Ok; }
    bool has_corruption() const { return status == ReadStatus::Corruption; }
};

struct WriteReport {
    bool ok = false;
    uint64_t commit_id = 0;
    uint32_t sectors_written = 0;
    std::string error;
};

// Embeddable dm-integrity style block mapping + WAL replay engine.
//
// Typical driver usage:
//   auto mem = std::make_shared<MemoryBlockDevice>(sector_count);
//   auto dev = IntegrityDevice::format(mem, cfg, std::make_unique<Crc32cTagCalculator>(), err);
//   WriteReport w = dev->write_sectors(0, data.data(), data.size());
//   std::vector<uint8_t> out;
//   ReadReport r = dev->read_sectors(0, 1, out);
class IntegrityDevice {
public:
    // Creates the on-media structures (superblock, zeroed journal and tag
    // areas) on a fresh backing device.
    static std::unique_ptr<IntegrityDevice> format(std::shared_ptr<IBlockDevice> device,
                                                   const LayoutConfig& config,
                                                   std::unique_ptr<ITagCalculator> tags,
                                                   std::string& error);

    // Opens an existing device, validates the superblock and runs journal
    // recovery (replaying only strictly valid contiguous committed segments).
    static std::unique_ptr<IntegrityDevice> open(std::shared_ptr<IBlockDevice> device,
                                                 std::unique_ptr<ITagCalculator> tags,
                                                 RecoveryReport& recovery,
                                                 std::string& error);

    const LayoutGeometry& geometry() const { return geometry_; }
    const LayoutConfig& config() const { return geometry_.config; }
    ITagCalculator& tag_calculator() const { return *tags_; }
    JournalRing& journal() { return *journal_; }

    uint64_t logical_sector_count() const { return geometry_.logical_sector_count; }
    uint32_t sector_size() const { return geometry_.config.sector_size; }
    uint32_t tag_size() const { return geometry_.config.tag_size; }

    // Atomic batch write. `byte_count` must be a positive multiple of the
    // sector size and the batch must fit max_batch_sectors and the logical
    // address space. Protocol: encode data+tags into a journal segment with a
    // fresh commit id and CRC (commit point), checkpoint to the interleaved
    // data/tag areas, then mark the slot checkpointed. A crash after the
    // commit point is healed by open() replay; a torn segment is truncated.
    WriteReport write_sectors(uint64_t lba, const uint8_t* data, size_t byte_count);

    // Reads `count` logical sectors starting at `lba`, verifies every tag and
    // returns precise corruption events. On corruption `data_out` still
    // contains the raw media bytes for driver-level handling.
    ReadReport read_sectors(uint64_t lba, uint32_t count, std::vector<uint8_t>& data_out) const;

    // Verifies the entire logical address space.
    ReadReport verify_all(std::vector<CorruptionEvent>& events) const;

    // Reads the persisted tag of one logical sector (metadata path).
    bool read_stored_tag(uint64_t lba, std::vector<uint8_t>& tag) const;

    // Computes the tag for one sector buffer using the configured calculator.
    std::vector<uint8_t> compute_tag(const uint8_t* sector_data) const;

    bool flush() { return device_->flush(); }

private:
    IntegrityDevice(std::shared_ptr<IBlockDevice> device, LayoutGeometry geometry,
                    std::unique_ptr<ITagCalculator> tags);

    bool apply_entry(const JournalEntry& entry, std::string& error);
    ReadReport verify_range(uint64_t lba, uint32_t count, std::vector<uint8_t>* data_out) const;
    void collect_event(uint64_t lba, const std::vector<uint8_t>& stored_tag,
                       const std::vector<uint8_t>& computed_tag, ReadReport& report) const;

    std::shared_ptr<IBlockDevice> device_;
    LayoutGeometry geometry_;
    std::unique_ptr<ITagCalculator> tags_;
    std::unique_ptr<JournalRing> journal_;
};

}  // namespace dm_integrity
