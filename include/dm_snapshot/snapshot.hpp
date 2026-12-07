#pragma once

#include "dm_snapshot/exception_store.hpp"

#include <cstdint>
#include <memory>
#include <mutex>
#include <vector>

namespace dmsnap {

// The simulated origin (primary) block volume.
class OriginVolume {
public:
    OriginVolume(ByteDevice& device, std::uint32_t chunk_size);

    std::uint32_t chunkSize() const noexcept { return chunk_size_; }
    std::uint64_t chunkCount() const { return device_.size() / chunk_size_; }
    ByteDevice& device() noexcept { return device_; }

    void readChunk(std::uint64_t chunk_id, std::uint8_t* out) const;
    void writeChunk(std::uint64_t chunk_id, const std::uint8_t* data);

private:
    ByteDevice& device_;
    std::uint32_t chunk_size_;
};

// One independent snapshot: its own COW byte device and exception table.
// Reads redirect through the table and fall back to the origin on a miss.
class Snapshot {
public:
    // Formats a fresh COW device and mounts the snapshot.
    static std::unique_ptr<Snapshot> create(ByteDevice& cow_device,
                                            OriginVolume& origin,
                                            std::uint32_t m);

    // Reopens a snapshot from an existing COW image (crash/restart path).
    static std::unique_ptr<Snapshot> reopen(ByteDevice& cow_device,
                                           OriginVolume& origin,
                                           RecoveryReport* report = nullptr);

    // Reads one chunk through the snapshot view. Returns true when the chunk
    // was redirected to a COW data chunk, false on origin fallback.
    bool readChunk(std::uint64_t chunk_id, std::uint8_t* out) const;

    // Write-path protocol for a single snapshot:
    //   lookup -> on miss copy the current origin block to the paired free
    //   data chunk and append the exception; then overwrite the origin chunk.
    // Repeated writes to an already protected chunk only update the origin.
    void writeOriginChunk(std::uint64_t chunk_id, const std::uint8_t* data);

    // COW protection only (no origin write). The fleet uses this to fan out
    // to every mounted snapshot before the single origin overwrite.
    void protectChunk(std::uint64_t chunk_id);

    // Online merge: walks live exceptions in reverse append order, writes the
    // saved old block back to the origin and atomically zeroes each record.
    // Safe to call again after a crash/restart: zeroed records are skipped.
    // Returns the number of records merged by this call.
    std::size_t merge();

    std::size_t exceptionCount() const { return store_->entryCount(); }
    ExceptionStore& store() noexcept { return *store_; }
    const ExceptionStore& store() const noexcept { return *store_; }
    ByteDevice& cowDevice() noexcept { return cow_device_; }
    OriginVolume& origin() noexcept { return origin_; }

private:
    Snapshot(ByteDevice& cow_device, OriginVolume& origin,
             std::unique_ptr<ExceptionStore> store);

    ByteDevice& cow_device_;
    OriginVolume& origin_;
    std::unique_ptr<ExceptionStore> store_;
};

// Driver-level coordinator for one origin with multiple independent snapshots.
// Every origin write is COW-protected by all mounted snapshots under one
// lock, then applied to the origin exactly once. The lock also makes the
// multi-threaded writer path safe for the simulated devices.
class SnapshotFleet {
public:
    explicit SnapshotFleet(OriginVolume& origin);

    Snapshot& addSnapshot(ByteDevice& cow_device, std::uint32_t m);
    Snapshot& reopenSnapshot(ByteDevice& cow_device,
                              RecoveryReport* report = nullptr);

    // Fans out COW protection to every snapshot and writes the origin once.
    void writeOriginChunk(std::uint64_t chunk_id, const std::uint8_t* data);

    std::vector<Snapshot*> snapshots() const;
    std::size_t snapshotCount() const { return snapshots_.size(); }
    std::mutex& mutex() noexcept { return mutex_; }

private:
    OriginVolume& origin_;
    std::vector<std::unique_ptr<Snapshot>> snapshots_;
    std::mutex mutex_;
};

}  // namespace dmsnap
