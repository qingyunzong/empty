#pragma once
#ifndef DRAID_DRAID_HPP
#define DRAID_DRAID_HPP

#include "draid/gf256.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace draid {

using byte_t = std::uint8_t;
using disk_id_t = std::uint32_t;
using row_t = std::uint64_t;
using offset_t = std::uint64_t;

constexpr std::uint32_t kInvalidSlot = std::numeric_limits<std::uint32_t>::max();
constexpr offset_t kInvalidLogicalOffset = std::numeric_limits<offset_t>::max();

enum class Role : std::uint8_t {
    Data = 0,
    Parity = 1,
    Spare = 2,
};

struct Config {
    std::uint32_t data_columns = 4;
    std::uint32_t parity_columns = 2;
    std::uint32_t spare_columns = 1;
    std::uint32_t disk_count = 8;
    std::uint64_t chunk_bytes = 4096;
    std::uint64_t stripe_count = 0;
    std::uint64_t seed = 0x6472616964323032ULL;
};

class DraidError : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

struct SliceLocation {
    row_t row = 0;
    std::uint32_t slot = 0;
    std::uint32_t column = 0;
    Role role = Role::Data;
    disk_id_t disk = 0;
    std::uint64_t slice_index = 0;
    offset_t slice_start = 0;
    offset_t within_slice = 0;
    offset_t logical_offset = kInvalidLogicalOffset;
};

struct MappedExtent {
    row_t row = 0;
    std::uint32_t slot = 0;
    std::uint32_t logical_column = 0;
    Role role = Role::Data;
    disk_id_t disk = 0;
    std::uint64_t slice_index = 0;
    offset_t slice_start = 0;
    offset_t chunk_offset = 0;
    offset_t disk_offset = 0;
    offset_t length = 0;
    offset_t logical_offset = 0;
};

struct RoleLoad {
    std::vector<std::uint64_t> data;
    std::vector<std::uint64_t> parity;
    std::vector<std::uint64_t> spare;
};

Config normalize_config(Config config);

class PermutationMap {
public:
    explicit PermutationMap(Config config);

    const Config& config() const noexcept;
    std::uint32_t data_columns() const noexcept;
    std::uint32_t parity_columns() const noexcept;
    std::uint32_t spare_columns() const noexcept;
    std::uint32_t disk_count() const noexcept;
    std::uint32_t active_width() const noexcept;
    std::uint32_t width() const noexcept;
    std::uint64_t chunk_bytes() const noexcept;
    row_t stripe_count() const noexcept;
    offset_t logical_capacity() const noexcept;

    disk_id_t disk_at(row_t row, std::uint32_t slot) const;
    std::vector<disk_id_t> stripe_disks(row_t row) const;
    std::vector<std::vector<disk_id_t>> ring_table() const;
    std::vector<disk_id_t> base_ring() const;
    std::uint32_t base_position(disk_id_t disk) const;

    std::uint64_t slice_index(disk_id_t disk, row_t row, std::uint32_t slot) const;
    std::uint64_t disk_slice_count(disk_id_t disk) const;
    SliceLocation locate_slot(row_t row, std::uint32_t slot) const;
    SliceLocation locate_data_chunk(row_t row, std::uint32_t data_column) const;
    std::optional<SliceLocation> locate_physical_slice(disk_id_t disk,
                                                      std::uint64_t slice_index) const;
    std::optional<SliceLocation> locate_physical_byte(disk_id_t disk,
                                                      offset_t byte_offset) const;

    std::vector<MappedExtent> map_logical_range(offset_t logical_offset,
                                                offset_t length) const;
    RoleLoad role_counts(row_t rows) const;

private:
    Config config_;
    std::vector<disk_id_t> base_ring_;
    std::vector<std::uint32_t> base_position_;
    std::vector<std::vector<std::uint32_t>> residue_order_;
};

class ISliceBackend {
public:
    virtual ~ISliceBackend() = default;

    virtual bool read(disk_id_t disk, offset_t byte_offset,
                      void* destination, std::size_t length) const = 0;
    virtual bool write(disk_id_t disk, offset_t byte_offset,
                       const void* source, std::size_t length) = 0;
    virtual bool is_failed(disk_id_t disk) const = 0;
    virtual void fail_disk(disk_id_t disk) = 0;
};

class MemoryDiskArray final : public ISliceBackend {
public:
    MemoryDiskArray(std::uint32_t disk_count, std::uint64_t chunk_bytes,
                    const std::vector<std::uint64_t>& slice_counts);

    static std::unique_ptr<MemoryDiskArray> create_for_layout(const PermutationMap& layout);

    bool read(disk_id_t disk, offset_t byte_offset,
              void* destination, std::size_t length) const override;
    bool write(disk_id_t disk, offset_t byte_offset,
               const void* source, std::size_t length) override;
    bool is_failed(disk_id_t disk) const override;
    void fail_disk(disk_id_t disk) override;
    void clear_failure(disk_id_t disk);
    std::uint64_t disk_bytes(disk_id_t disk) const;

private:
    struct Disk {
        std::vector<byte_t> bytes;
        mutable std::mutex mutex;
        std::atomic<bool> failed{false};
    };

    std::vector<std::unique_ptr<Disk>> disks_;
    std::uint64_t chunk_bytes_ = 0;
};

class RaidZCodec {
public:
    RaidZCodec(std::uint32_t data_columns, std::uint32_t parity_columns,
               std::uint64_t chunk_bytes);

    std::uint32_t data_columns() const noexcept;
    std::uint32_t parity_columns() const noexcept;
    std::uint64_t chunk_bytes() const noexcept;

    void encode_parity(const std::vector<std::vector<byte_t>>& data_chunks,
                       std::vector<std::vector<byte_t>>& parity_chunks) const;
    bool decode_stripe(std::vector<std::vector<byte_t>>& stripe_slots,
                       std::uint32_t data_columns) const;
    bool verify_stripe(const std::vector<std::vector<byte_t>>& stripe_slots,
                       std::uint32_t data_columns) const;

private:
    std::uint32_t data_columns_;
    std::uint32_t parity_columns_;
    std::uint64_t chunk_bytes_;
    std::vector<std::vector<byte_t>> coefficient_;
};

class TakeoverMap {
public:
    TakeoverMap(row_t stripe_count, std::uint32_t active_slots);

    std::uint32_t replacement_slot(row_t row, std::uint32_t active_slot) const;
    void assign(row_t row, std::uint32_t active_slot, std::uint32_t replacement_slot);
    void clear_row(row_t row);

private:
    std::vector<std::vector<std::uint32_t>> replacement_;
};

struct RebuildOptions {
    std::uint32_t workers = 1;
    std::function<void(row_t row, std::uint64_t completed_rows,
                        std::uint64_t total_rows)> on_row_completed;
};

struct RebuildReport {
    std::uint64_t physical_disks_scanned = 0;
    std::uint64_t rows_scanned = 0;
    std::uint64_t rows_repaired = 0;
    std::uint64_t slots_reconstructed = 0;
    std::uint64_t bytes_written = 0;
    std::uint64_t passes = 0;
    std::uint32_t worker_count = 0;
    std::vector<disk_id_t> failed_disks;
    bool ok = false;
    std::string error;
};

struct RowRepairOutcome {
    bool repaired = false;
    std::uint32_t reconstructed_slots = 0;
    std::uint64_t bytes_written = 0;
};

class RebuildEngine {
public:
    RebuildEngine(const PermutationMap& layout, RaidZCodec& codec,
                  ISliceBackend& backend, TakeoverMap& takeover);

    void fail_disk(disk_id_t disk);
    std::vector<disk_id_t> failed_disks() const;
    bool is_failed(disk_id_t disk) const;
    std::uint64_t completed_row_count() const noexcept;
    std::uint64_t bytes_written() const noexcept;

    RebuildReport rebuild(const RebuildOptions& options = RebuildOptions{});
    RowRepairOutcome repair_row(row_t row);
    std::vector<row_t> damaged_rows() const;

private:
    std::set<disk_id_t> snapshot_failures() const;
    std::vector<row_t> scan_damaged_rows(const std::set<disk_id_t>& failed) const;

    const PermutationMap& layout_;
    RaidZCodec& codec_;
    ISliceBackend& backend_;
    TakeoverMap& takeover_;

    mutable std::mutex failure_mutex_;
    std::set<disk_id_t> failed_disks_;
    std::atomic<std::uint64_t> failure_generation_{0};
    std::atomic<std::uint64_t> completed_rows_{0};
    std::atomic<std::uint64_t> bytes_written_{0};
};

class DraidVolume {
public:
    explicit DraidVolume(Config config,
                         std::unique_ptr<ISliceBackend> backend = nullptr);

    const Config& config() const noexcept;
    const PermutationMap& layout() const noexcept;
    RaidZCodec& codec() noexcept;
    const RaidZCodec& codec() const noexcept;
    ISliceBackend& backend() noexcept;
    TakeoverMap& takeover() noexcept;
    RebuildEngine& rebuild_engine() noexcept;
    offset_t logical_capacity() const noexcept;

    bool write_logical(offset_t logical_offset, const byte_t* data,
                       std::size_t length);
    bool read_logical(offset_t logical_offset, byte_t* destination,
                      std::size_t length) const;

    void fail_disk(disk_id_t disk);
    RebuildReport rebuild(std::uint32_t workers = 1,
                          RebuildOptions options = RebuildOptions{});

private:
    using Chunk = std::vector<byte_t>;

    static std::unique_ptr<ISliceBackend> default_backend(
        const PermutationMap& layout, std::unique_ptr<ISliceBackend> backend);

    SliceLocation resolve_slot(row_t row, std::uint32_t slot) const;
    bool read_slot(row_t row, std::uint32_t slot, Chunk& chunk) const;
    bool write_slot(row_t row, std::uint32_t slot, const Chunk& chunk);
    bool read_data_chunk(row_t row, std::uint32_t data_column, Chunk& chunk) const;
    bool recover_data_chunk(row_t row, std::uint32_t data_column, Chunk& chunk) const;

    Config config_;
    PermutationMap layout_;
    std::unique_ptr<ISliceBackend> backend_;
    RaidZCodec codec_;
    TakeoverMap takeover_;
    RebuildEngine engine_;
};

} // namespace draid

#endif
