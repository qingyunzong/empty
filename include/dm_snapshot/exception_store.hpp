#pragma once

#include "dm_snapshot/byte_device.hpp"

#include <cstdint>
#include <memory>
#include <string>
#include <stdexcept>
#include <unordered_map>
#include <vector>

namespace dmsnap {

// Persistent format constants.
//
// COW volume layout (chunk 0 is the persistent header):
//
//   chunk 0            : persistent header
//   cycle k (k = 0..)  : 1 metadata chunk at metaChunk(k)
//                        followed by M data chunks at dataChunk(k, 0..M-1)
//
//   metaChunk(k)      = 1 + k * (M + 1)
//   dataChunk(k, j)   = metaChunk(k) + 1 + j
//
// Each metadata chunk holds M records of 16 bytes: little-endian u64
// old_chunk followed by little-endian u64 new_chunk. The first (0, 0) record
// is the scan terminator (unused tail of the region).
constexpr std::uint32_t kFormatVersion = 1;
constexpr std::uint32_t kHeaderValidFlag = 0x1u;
constexpr std::size_t kEntrySize = 16;
constexpr std::size_t kHeaderFieldsBytes = 24;  // magic[8] + 3*u32 + m u32

// On-disk header (inside chunk 0), all multi-byte integers are little-endian:
//   offset 0  : magic "DM-SNAP1" (8 bytes)
//   offset 8  : format version (u32)
//   offset 12 : flags (u32, bit 0 = valid)
//   offset 16 : chunk_size in bytes (u32)
//   offset 20 : M, entries per metadata region / data chunks per cycle (u32)
//   offset 24 : reserved zero padding up to chunk_size
struct HeaderInfo {
    char magic[8] = {'D', 'M', '-', 'S', 'N', 'A', 'P', '1'};
    std::uint32_t version = kFormatVersion;
    std::uint32_t flags = kHeaderValidFlag;
    std::uint32_t chunk_size = 0;
    std::uint32_t m = 0;
};

struct ExceptionEntry {
    std::uint64_t old_chunk = 0;
    std::uint64_t new_chunk = 0;

    bool isSentinel() const { return old_chunk == 0 && new_chunk == 0; }
};

static_assert(sizeof(ExceptionEntry) == kEntrySize,
              "exception record must be exactly 16 bytes");

// Physical location of one exception record and its paired data chunk.
struct SlotLocation {
    std::uint64_t region = 0;       // metadata region index k
    std::uint32_t slot = 0;         // record index j inside the region (0..M-1)
    std::uint64_t meta_chunk = 0;   // absolute COW chunk of the metadata region
    std::uint64_t data_chunk = 0;   // absolute COW chunk paired with this slot
    std::size_t meta_offset = 0;    // byte offset of the 16-byte record
};

struct LiveEntry {
    ExceptionEntry entry;
    SlotLocation slot;
};

struct OpenOptions {
    // When > 0, records whose old_chunk is outside [0, origin_chunk_count)
    // are treated as torn/corrupt tail records and repaired.
    std::uint64_t origin_chunk_count = 0;
    // Zero malformed/torn tail slots discovered while scanning.
    bool repair_torn = true;
};

struct RecoveryReport {
    std::size_t scanned_regions = 0;
    std::size_t valid_entries = 0;
    std::size_t torn_slots_repaired = 0;
};

class DmsnapError : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

// Persistent dm-snapshot exception table engine. One instance owns the
// exception mapping of a single snapshot's COW volume.
//
// Durable append protocol (driven by Snapshot):
//   1. copy the origin old block into slot.data_chunk (full chunk write+flush)
//   2. append the 16-byte (old, new) record at slot.meta_offset (write+flush)
// Merge commit: write the block back to the origin first, then zero the
// 16-byte record (single 16-byte write+flush). Zeroed records are the crash
// markers that make merge resume idempotent.
class ExceptionStore {
public:
    // Formats a fresh COW device: writes the persistent header. The device
    // should be zero-initialized (MemoryByteDevice is; FileByteDevice::create
    // creates a zeroed sparse file).
    static std::unique_ptr<ExceptionStore> format(ByteDevice& device,
                                                  std::uint32_t chunk_size,
                                                  std::uint32_t m);

    // Opens an existing COW image, validates the header and rebuilds the live
    // table by scanning regions in layout order.
    static std::unique_ptr<ExceptionStore> open(
        ByteDevice& device, const OpenOptions& options = {},
        RecoveryReport* report = nullptr);

    static HeaderInfo readHeader(ByteDevice& device);

    std::uint32_t chunkSize() const noexcept { return chunk_size_; }
    std::uint32_t m() const noexcept { return m_; }
    std::size_t deviceChunks() const noexcept { return total_chunks_; }

    // Number of metadata regions whose first byte is inside the device.
    std::size_t regionCount() const;
    // Maximum number of exception records the geometry can hold on this device.
    std::size_t capacityEntries() const;

    std::size_t entryCount() const { return table_.size(); }

    // Live records in strict append/layout order.
    const std::vector<LiveEntry>& orderedEntries() const { return table_; }

    bool lookup(std::uint64_t old_chunk, ExceptionEntry& result) const;
    bool hasException(std::uint64_t old_chunk) const;
    SlotLocation locationOf(std::uint64_t old_chunk) const;

    // Finds the next free canonical slot: the first geometric slot (region
    // then slot order) that has no live record. This is exactly the first
    // (0,0) sentinel a forward scan would encounter.
    SlotLocation allocateSlot() const;

    // Durably writes the (old_chunk, data_chunk) record at `location` and
    // inserts it into the in-memory table.
    void appendRecord(const SlotLocation& location,
                      std::uint64_t old_chunk);

    // Durably zeroes the record at `location` (merge commit marker) and
    // removes it from the in-memory table.
    void zeroRecord(const SlotLocation& location);

    // Raw record access (used by layout tests and recovery tooling).
    ExceptionEntry readRecord(const SlotLocation& location) const;

    static std::uint64_t metaChunkIndex(std::uint32_t m,
                                        std::uint64_t region);
    static std::uint64_t dataChunkIndex(std::uint32_t m,
                                         std::uint64_t region,
                                         std::uint32_t slot);
    static std::size_t recordOffset(std::uint32_t chunk_size,
                                    std::uint32_t m, std::uint64_t region,
                                    std::uint32_t slot);

    ByteDevice& device() noexcept { return device_; }
    const ByteDevice& device() const noexcept { return device_; }

private:
    ExceptionStore(ByteDevice& device, std::uint32_t chunk_size,
                   std::uint32_t m);

    void writeHeader();
    void scanAndRecover(const OpenOptions& options, RecoveryReport* report);
    SlotLocation makeLocation(std::uint64_t region, std::uint32_t slot) const;
    bool slotOccupied(const SlotLocation& location) const;
    void insertIntoTable(const ExceptionEntry& entry,
                        const SlotLocation& location);

    ByteDevice& device_;
    std::uint32_t chunk_size_;
    std::uint32_t m_;
    std::size_t total_chunks_;
    std::vector<LiveEntry> table_;
    std::unordered_map<std::uint64_t, LiveEntry> table_by_old_;
};

}  // namespace dmsnap
