// SPDX-License-Identifier: MIT
//
// Embeddable C++17 FAT32 / VFAT image read-write, LFN codec and
// consistency-repair core. Standard library only.
#pragma once

#include "fat32/lfn.hpp"

#include <cstdint>
#include <stdexcept>
#include <string>
#include <vector>

namespace fat32 {

class FatError : public std::runtime_error {
public:
    explicit FatError(const std::string& message) : std::runtime_error(message) {}
};

// Parsed BPB / derived geometry. All on-disk fields are little-endian.
struct Geometry {
    uint16_t bytesPerSector = 512;
    uint8_t sectorsPerCluster = 1;
    uint16_t reservedSectors = 32;
    uint8_t numFats = 2;
    uint32_t totalSectors = 0;        // totalSectors32 (FAT32)
    uint32_t fatSizeSectors = 0;      // sectors per FAT
    uint32_t rootCluster = 2;
    uint16_t fsInfoSector = 1;
    uint16_t backupBootSector = 6;
    uint16_t extFlags = 0;
    uint8_t media = 0xF8;
    uint32_t volumeId = 0;

    uint32_t clusterBytes() const {
        return static_cast<uint32_t>(bytesPerSector) * sectorsPerCluster;
    }
    uint32_t fat0ByteStart() const {
        return static_cast<uint32_t>(reservedSectors) * bytesPerSector;
    }
    uint32_t fatByteStart(uint32_t copy) const {
        return fat0ByteStart() + copy * fatSizeSectors * bytesPerSector;
    }
    uint32_t dataStartSector() const {
        return reservedSectors + static_cast<uint32_t>(numFats) * fatSizeSectors;
    }
    uint32_t dataByteStart() const { return dataStartSector() * bytesPerSector; }
    uint32_t totalDataClusters() const {
        return (totalSectors - dataStartSector()) / sectorsPerCluster;
    }
    uint32_t clusterByteOffset(uint32_t cluster) const {
        return dataByteStart() + (cluster - 2u) * clusterBytes();
    }
    uint32_t fatEntryByteOffset(uint32_t cluster) const {
        return fat0ByteStart() + cluster * 4u;
    }
    uint32_t fatRegionBytes() const { return fatSizeSectors * bytesPerSector; }
};

struct DirEntry {
    std::u16string longName;  // decoded UTF-16 LFN (empty when no LFN)
    std::string name;         // UTF-8 long name, or formatted 8.3 fallback
    std::string shortName;    // formatted uppercase "BASE.EXT"
    uint8_t attr = 0;
    uint32_t firstCluster = 0;
    uint32_t size = 0;
    bool hasLfn = false;

    bool isDirectory() const { return (attr & lfn::ATTR_DIRECTORY) != 0; }
    bool isVolumeLabel() const { return (attr & 0x08) != 0; }
};

// A fully parsed directory group: optional LFN run + the short entry.
struct ParsedEntry {
    DirEntry entry;
    uint32_t shortSlotOffset = 0;                  // image byte offset of short slot
    std::vector<uint32_t> lfnSlotOffsets;          // physical on-disk order
    std::vector<uint32_t> groupSlotOffsets;        // LFN slots then short slot
    bool lfnChecksumOk = true;
    bool lfnStructurallyValid = true;
};

// Raw slot-run view used by the repair engine (also sees orphan LFN runs).
struct DirSlotGroup {
    std::vector<uint32_t> lfnOffsets;  // physical order
    uint32_t shortOffset = 0;          // 0 when the LFN run has no live short
    bool hasShort = false;
    uint8_t checksumInLfn = 0;
    uint8_t expectedChecksum = 0;
};

struct FsInfoState {
    bool leadSignatureOk = false;   // 0x41615252 at offset 0
    bool structSignatureOk = false; // 0x61417272 at offset 484
    bool trailSignatureOk = false; // 0xAA55 at offset 508
    uint32_t freeCount = 0xFFFFFFFFu;
    uint32_t nextFree = 0xFFFFFFFFu;
};

enum class OrphanPolicy {
    Reclaim,   // mark orphaned allocated clusters free in the FAT
    LostDir,   // recover orphan chains as FILEnnnn.CHK under /LOST.DIR
};

enum class RepairActionKind {
    LoopTruncated,
    ChainTruncated,
    CrossLinkedCopied,
    OrphanReclaimed,
    OrphanToLostDir,
    LfnChecksumFixed,
    LfnSlotsCleared,
    FatMirrorsSynced,
    FsInfoRebuilt,
};

struct RepairAction {
    RepairActionKind kind;
    std::string path;
    std::string detail;
    uint32_t clusters = 0;
};

struct RepairOptions {
    OrphanPolicy orphanPolicy = OrphanPolicy::LostDir;
    bool repairLfn = true;
    bool syncFatMirrors = true;
    bool updateFsInfo = true;
};

struct RepairReport {
    bool ok = true;
    std::vector<RepairAction> actions;
    std::vector<std::string> errors;
    uint32_t fatMirrorMismatchEntries = 0;
    uint32_t freeClustersBefore = 0;
    uint32_t freeClustersAfter = 0;

    void add(RepairActionKind kind, std::string path, std::string detail,
             uint32_t clusters = 0);
    bool hasAction(RepairActionKind kind) const;
    size_t countAction(RepairActionKind kind) const;
    std::string summary() const;
};

struct ChainWalk {
    enum class Status {
        EndOfChain,
        Cycle,
        BadCluster,
        InvalidCluster,
        TooLong,
    };
    Status status = Status::EndOfChain;
    std::vector<uint32_t> clusters;  // unique clusters in chain order
    uint32_t cycleStartIndex = 0;    // index of the first repeated cluster
};

class FatImage {
public:
    // Create a fresh, valid FAT32 image with the given geometry.
    static FatImage format(uint32_t totalSectors = 4096,
                           uint16_t bytesPerSector = 512,
                           uint8_t sectorsPerCluster = 1,
                           uint16_t reservedSectors = 32);

    static FatImage fromBytes(std::vector<uint8_t> image);
    static FatImage openFile(const std::string& path);
    void saveFile(const std::string& path) const;

    const Geometry& geometry() const { return m_geo; }
    std::vector<uint8_t>& imageBytes() { return m_image; }
    const std::vector<uint8_t>& imageBytes() const { return m_image; }

    // Bounds-checked little-endian accessors.
    uint8_t readByte(uint32_t offset) const;
    void writeByte(uint32_t offset, uint8_t value);
    uint16_t readLe16(uint32_t offset) const;
    uint32_t readLe32(uint32_t offset) const;
    void writeLe16(uint32_t offset, uint16_t value);
    void writeLe32(uint32_t offset, uint32_t value);

    // ---- FAT32 table access ----
    // Raw 32-bit entry (including the reserved high 4 bits).
    uint32_t fatRaw(uint32_t cluster) const;
    // Entry masked to the used low 28 bits.
    uint32_t fatEntry(uint32_t cluster) const;
    // Update the low 28 bits of an entry; the existing high 4 bits are
    // preserved. Written to every FAT copy.
    void fatWrite(uint32_t cluster, uint32_t value28);
    // Write an exact raw 32-bit entry to every FAT copy.
    void fatWriteRaw(uint32_t cluster, uint32_t raw);
    // Copy FAT copy 0 over all remaining FAT copies.
    void fatSyncMirrors();
    uint32_t countFreeClusters() const;
    uint32_t firstFreeCluster(uint32_t hint = 2) const;
    // Allocate one free cluster: marks it EOC and zeroes its contents.
    uint32_t allocateCluster();
    // Mark every cluster of a chain free (cycle-safe).
    void freeChain(uint32_t start);
    // Follow a chain with cycle / bad / invalid detection.
    ChainWalk walkChain(uint32_t start) const;
    std::vector<uint8_t> readCluster(uint32_t cluster) const;
    void writeCluster(uint32_t cluster, const uint8_t* data, uint32_t length);

    // ---- FSInfo ----
    FsInfoState readFsInfo() const;
    void writeFsInfo(uint32_t freeCount, uint32_t nextFree);

    // ---- Directories and files ----
    std::vector<ParsedEntry> readDirectoryParsed(uint32_t dirCluster) const;
    // Raw slot-group scan, including orphan LFN runs (repair support).
    std::vector<DirSlotGroup> scanDirectorySlots(uint32_t dirCluster) const;
    // Every 32-byte slot address of a directory chain (tooling/tests).
    std::vector<uint32_t> allDirectorySlotAddresses(uint32_t dirCluster) const;
    std::vector<DirEntry> listDirectory(const std::string& path) const;
    bool exists(const std::string& path) const;
    DirEntry stat(const std::string& path) const;
    uint32_t resolveDirectoryCluster(const std::string& path) const;
    std::vector<uint32_t> chainOfPath(const std::string& path) const;

    std::vector<uint8_t> readFile(const std::string& path) const;
    void writeFile(const std::string& path, const std::vector<uint8_t>& data);
    void writeFile(const std::string& path, const std::string& text);
    void createDirectory(const std::string& path);
    void remove(const std::string& path);  // file or empty directory
    void rename(const std::string& oldPath, const std::string& newPath);

    // Insert a directory entry (LFN + generated 8.3 alias) naming an
    // already-allocated cluster chain. Returns the generated short name.
    std::string insertDirectoryEntry(uint32_t parentCluster,
                                      const std::u16string& longName,
                                      uint8_t attr,
                                      uint32_t firstCluster,
                                      uint32_t size);
    // Mark every slot of a group deleted (first byte -> 0xE5).
    void eraseGroup(const std::vector<uint32_t>& slotOffsets);
    void patchShortCluster(uint32_t shortSlotOffset, uint32_t cluster);
    void patchShortSize(uint32_t shortSlotOffset, uint32_t size);

    // ---- FAT marker classification (operates on the masked 28-bit value) ----
    static bool isEndOfChain(uint32_t value28) {
        return value28 >= 0x0FFFFFF8u && value28 <= 0x0FFFFFFFu;
    }
    static bool isBadCluster(uint32_t value28) { return value28 == 0x0FFFFFF7u; }
    static bool isDataCluster(uint32_t cluster, const Geometry& geo) {
        return cluster >= 2u && cluster <= geo.totalDataClusters();
    }

private:
    FatImage() = default;
    void parseGeometry();
    uint32_t slotsPerCluster() const { return m_geo.clusterBytes() / 32u; }
    std::vector<uint32_t> directorySlotAddresses(uint32_t dirCluster) const;
    uint32_t lastClusterOfChain(uint32_t start) const;
    std::vector<uint32_t> findFreeSlotRun(uint32_t dirCluster, uint32_t count);
    uint32_t parentClusterForPath(const std::string& path, std::string& baseName) const;
    bool findEntryInDir(uint32_t dirCluster, const std::string& nameUtf8,
                        ParsedEntry& out) const;
    void writeShortEntry(uint32_t offset, const std::array<uint8_t, 11>& field,
                         uint8_t attr, uint32_t firstCluster, uint32_t size);
    uint32_t allocateChain(const std::vector<uint8_t>& data);

    std::vector<uint8_t> m_image;
    Geometry m_geo;
};

// Consistency check + repair engine.
RepairReport checkAndRepair(FatImage& image,
                            const RepairOptions& options = RepairOptions{});

// Split a path on '/' and '\\' (empty components skipped).
std::vector<std::string> splitPath(const std::string& path);

}  // namespace fat32
