#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

#include "lsfs/block_allocator.hpp"
#include "lsfs/block_device.hpp"
#include "lsfs/dir_codec.hpp"
#include "lsfs/metadata.hpp"

namespace lsfs {

struct FilesystemConfig {
    // Compaction watermark as a numerator/denominator of the block size.
    // A metadata block whose write offset crosses this fraction is compacted.
    std::uint32_t watermarkNumerator = 3;
    std::uint32_t watermarkDenominator = 4;
};

struct DirEntryInfo {
    std::string name;
    std::uint8_t kind = 0;  // KIND_DIRECTORY / KIND_FILE
    std::uint32_t inode = 0;
    std::uint32_t size = 0;
};

struct FsUsage {
    std::uint32_t blockSize = 0;
    std::uint32_t blockCount = 0;
    std::uint32_t usedBlocks = 0;
    std::uint32_t freeBlocks = 0;
    std::uint32_t metadataPairSegments = 0;
    std::uint32_t directoryCount = 0;
    std::uint32_t fileCount = 0;
    std::uint32_t maxInode = 0;
};

// Result of a copy-on-write CTZ chain rebuild.  `oldPhysical` maps old
// ordinals to physical blocks; the first `reuseCount` leading ordinals are
// shared with the new version and must not be freed.
struct ChainVersion {
    EntryRecord entry;
    std::vector<std::uint32_t> oldPhysical;
    std::uint32_t reuseCount = 0;
};

// Path-based log filesystem kernel on top of a simulated NOR block device.
//
// Durability model: every metadata mutation is a CRC-closed tag commit on a
// dual-block pair (or a chain of pairs).  The directory entry that points at
// a new file version / child directory is published by the final commit, so a
// power cut at any byte leaves the previous consistent state after mount.
class Filesystem {
public:
    static constexpr std::uint32_t ROOT_INODE = 1;
    static constexpr std::uint32_t ROOT_BLOCK0 = 0;
    static constexpr std::uint32_t ROOT_BLOCK1 = 1;
    static constexpr const char* ROOT_PATH = "/";

    Filesystem(BlockDevice& device, FilesystemConfig config = {});

    // Format the device with the root directory metadata pair at blocks 0/1
    // and mount the fresh filesystem.
    int format();

    // Recover and mount an already formatted device.
    int mount();

    int mkdir(const std::string& path);
    int createFile(const std::string& path);

    // Convenience whole-file helpers.
    int writeAll(const std::string& path,
                 const std::vector<std::uint8_t>& data);
    int readAll(const std::string& path, std::vector<std::uint8_t>& out);

    // Random-access IO with copy-on-write CTZ versions.
    int writeAt(const std::string& path, std::uint64_t offset,
                const std::uint8_t* data, std::size_t length);
    int readAt(const std::string& path, std::uint64_t offset,
               std::uint8_t* buffer, std::size_t length,
               std::size_t& bytesRead);
    int truncate(const std::string& path, std::uint64_t newSize);

    int unlink(const std::string& path);   // regular file
    int rmdir(const std::string& path);    // empty directory

    int listDir(const std::string& path, std::vector<DirEntryInfo>& out);
    int stat(const std::string& path, DirEntryInfo& out);

    // Verification / diagnostics.
    std::set<std::uint32_t> collectReachableBlocks() const;
    FsUsage usage() const;
    int checkConsistency(std::string* report = nullptr) const;
    int debugSeekSteps(const std::string& path, std::uint64_t offset,
                       std::uint32_t& steps);

    BlockAllocator& allocator() { return allocator_; }
    const BlockAllocator& allocator() const { return allocator_; }
    std::uint32_t nextInode() const { return next_inode_; }
    bool mounted() const { return mounted_; }

    static std::vector<std::string> splitPath(const std::string& path);

private:
    struct Directory {
        std::uint32_t inode = 0;
        std::unique_ptr<MetaChain> chain;
        std::map<std::string, EntryRecord> entries;
    };

    ChainConfig chainConfig() const;
    AllocBlockFn allocBlockFn();
    std::unique_ptr<MetaChain> makeChain();

    int loadDirectory(std::uint32_t inode, std::uint32_t block0,
                      std::uint32_t block1, Directory*& directory);
    void foldChainInto(Directory& directory) const;

    int resolveParent(const std::string& path, Directory*& parent,
                       std::string& baseName);
    int resolveEntry(const std::string& path, Directory*& parent,
                     std::string& name, EntryRecord& entry);
    int resolveDirectory(const std::string& path, Directory*& directory);

    int walkReachable(std::set<std::uint32_t>& blocks,
                       std::uint32_t* maxInode, std::uint32_t* directoryCount,
                       std::uint32_t* fileCount,
                       std::uint32_t* pairSegments) const;

    // COW rebuild of a file CTZ chain.  When patchLength > 0 the byte range
    // [patchOffset, patchOffset+patchLength) is overwritten; otherwise the
    // chain is resized to newSize (truncation).  `out` is the new entry.
    int rebuildFileChain(const EntryRecord& current, std::uint64_t newSize,
                         std::uint64_t patchOffset, const std::uint8_t* patch,
                         std::size_t patchLength, ChainVersion& version);

    int commitEntry(Directory& parent, const EntryRecord& entry);
    void freeFileBlocks(const EntryRecord& entry);
    void freeDirectoryBlocks(const Directory& directory);

    BlockDevice& dev_;
    FilesystemConfig config_;
    std::uint32_t block_size_;
    std::uint32_t block_count_;
    BlockAllocator allocator_;
    std::map<std::uint32_t, std::unique_ptr<Directory>> directories_;
    std::uint32_t next_inode_ = ROOT_INODE + 1;
    bool mounted_ = false;
};

}  // namespace lsfs
