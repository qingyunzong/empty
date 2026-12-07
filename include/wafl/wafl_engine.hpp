#pragma once

#include <cstddef>
#include <cstdint>
#include <array>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

namespace wafl {

inline constexpr uint32_t kMaxSnapshotSlots = 31;
inline constexpr uint32_t kActiveOwnerBit = 1u << 0;

class EngineError : public std::runtime_error {
public:
    explicit EngineError(const std::string& message) : std::runtime_error(message) {}
};

class IBlockDevice {
public:
    virtual ~IBlockDevice() = default;

    virtual uint32_t blockSize() const = 0;
    virtual uint64_t blockCount() const = 0;
    virtual void readBlock(uint64_t blockId, void* destination) const = 0;
    virtual void writeBlock(uint64_t blockId, const void* source) = 0;
};

class MemoryBlockDevice final : public IBlockDevice {
public:
    MemoryBlockDevice(uint64_t blockCount, uint32_t blockSize);

    uint32_t blockSize() const override;
    uint64_t blockCount() const override;
    void readBlock(uint64_t blockId, void* destination) const override;
    void writeBlock(uint64_t blockId, const void* source) override;

    const std::vector<uint8_t>& image() const noexcept;

private:
    uint32_t blockSize_;
    uint64_t blockCount_;
    std::vector<uint8_t> image_;
};

struct Config {
    uint32_t blockSize = 1024;
    uint64_t blockCount = 16384;
    uint32_t maxFiles = 16;
};

struct SnapshotInfo {
    uint32_t slot = 0;
    uint32_t ownerBit = 0;
    uint64_t rootBlock = 0;
    uint64_t sequence = 0;
};

struct SnapshotDeletionReport {
    uint32_t slot = 0;
    uint64_t visitedBlocks = 0;
    uint64_t reclaimedBlocks = 0;
    uint64_t reclaimedBytes = 0;
};

struct SnapshotStats {
    uint32_t slot = 0;
    uint64_t rootBlock = 0;
    uint64_t ownedBlocks = 0;
    uint64_t exclusiveBlocks = 0;
    uint64_t reclaimableBytes = 0;
};

struct VolumeStats {
    uint64_t totalBlocks = 0;
    uint64_t systemBlocks = 0;
    uint64_t dataBlocks = 0;
    uint64_t summaryOwnedBlocks = 0;
    uint64_t freeBlocks = 0;
    uint64_t activeOwnedBlocks = 0;
    uint64_t activeBytes = 0;
    uint64_t freeBytes = 0;
    uint64_t snapshotOwnedBlocks[kMaxSnapshotSlots] = {};
    uint64_t snapshotExclusiveBlocks[kMaxSnapshotSlots] = {};
    std::vector<SnapshotStats> snapshots;
};

struct VerificationReport {
    bool ok = false;
    uint64_t activeReachableBlocks = 0;
    uint64_t snapshotReachableBlocks[kMaxSnapshotSlots] = {};
    std::vector<std::string> errors;
};

class WaflVolume {
public:
    class Impl;

    static std::unique_ptr<WaflVolume> format(IBlockDevice& device, const Config& config);
    static std::unique_ptr<WaflVolume> recover(IBlockDevice& device);

    ~WaflVolume();
    WaflVolume(const WaflVolume&) = delete;
    WaflVolume& operator=(const WaflVolume&) = delete;

    uint64_t createFile();
    void write(uint64_t fileId, uint64_t offset, const void* data, size_t size);
    size_t read(uint64_t fileId, uint64_t offset, void* buffer, size_t size) const;
    uint64_t fileSize(uint64_t fileId) const;
    void truncate(uint64_t fileId, uint64_t newSize);

    uint32_t createSnapshot();
    void deleteSnapshot(uint32_t slot);
    SnapshotDeletionReport deleteSnapshotWithReport(uint32_t slot);
    bool hasSnapshot(uint32_t slot) const;
    std::vector<SnapshotInfo> snapshots() const;
    size_t readSnapshot(uint32_t slot, uint64_t fileId, uint64_t offset,
                        void* buffer, size_t size) const;
    uint64_t snapshotFileSize(uint32_t slot, uint64_t fileId) const;

    uint64_t snapshotReclaimableBytes(uint32_t slot) const;
    VolumeStats stats() const;
    VerificationReport verify() const;

    void checkpoint();
    uint64_t sequence() const;
    uint32_t activeCheckpointBank() const;
    const Config& config() const;

private:
    explicit WaflVolume(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl_;
};

}  // namespace wafl
