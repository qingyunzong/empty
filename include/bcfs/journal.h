// Circular journal stream with monotonic journal_seq numbers and per-entry
// CRC protection.  Entries pack one or more bkey mutations as a transaction.
// The stream lives on a fixed-size ring device: when an entry does not fit
// before the physical end it is preceded by a padding record and wraps to
// offset 0.  Torn (half-written) trailing records are detected by their CRC
// and dropped during recovery; entries overwritten after a wrap are reclaimed
// through a previous-sequence linkage check.
#ifndef BCFS_JOURNAL_H
#define BCFS_JOURNAL_H

#include <cstdint>
#include <string>
#include <vector>

#include "bcfs/bkey.h"

namespace bcfs {

// Byte-addressable storage backing the ring (memory in tests, a block device
// in a real deployment).
class IDevice {
public:
    virtual ~IDevice() = default;
    [[nodiscard]] virtual std::size_t size() const = 0;
    // Returns false on an out-of-range read; partial trailing reads are
    // reported as false so torn records are visible to the caller.
    virtual bool read(std::size_t offset, void* dst, std::size_t len) const = 0;
    virtual void write(std::size_t offset, const void* src,
                       std::size_t len) = 0;
};

class MemoryDevice : public IDevice {
public:
    explicit MemoryDevice(std::size_t capacity)
        : bytes_(capacity, 0), capacity_(capacity) {}
    [[nodiscard]] std::size_t size() const override { return capacity_; }
    bool read(std::size_t offset, void* dst, std::size_t len) const override;
    void write(std::size_t offset, const void* src,
               std::size_t len) override;
    // Test helper: truncate the logical tail so the last entry looks torn.
    void simulate_torn_tail();

private:
    std::string bytes_;
    std::size_t capacity_;
    std::size_t logical_len_ = 0;
};

struct JournalEntry {
    uint64_t journal_seq = 0;
    uint64_t prev_seq = 0;
    MutationBatch mutations;
};

struct JournalScan {
    std::vector<JournalEntry> entries;      // chain order, ascending seq
    std::size_t torn_records = 0;           // CRC/header failures encountered
    std::size_t stale_records = 0;          // records cut off by ring overwrite
    uint64_t oldest_seq = 0;
    uint64_t newest_seq = 0;
};

class RingJournal {
public:
    explicit RingJournal(IDevice* device);

    // Allocate the next monotonic sequence and append a packed transaction.
    // Entries whose sequence is <= `durable_watermark` are eligible for
    // overwrite on wrap.
    uint64_t append(const MutationBatch& batch, uint64_t durable_watermark);

    // Re-scan the whole ring and reconstruct the valid entry chain.
    [[nodiscard]] JournalScan scan() const;

    [[nodiscard]] uint64_t next_seq() const noexcept { return next_seq_; }

    // Serialization of a mutation batch (also reused by other components).
    [[nodiscard]] static std::string encode_payload(const MutationBatch& batch);
    [[nodiscard]] static bool decode_payload(const std::string& bytes,
                                             MutationBatch& out) noexcept;

private:
    IDevice* device_;
    std::size_t write_pos_ = 0;
    uint64_t next_seq_ = 1;
    uint64_t prev_seq_ = 0;

    void write_bytes(std::size_t offset, const void* src, std::size_t len);
};

}  // namespace bcfs

#endif  // BCFS_JOURNAL_H
