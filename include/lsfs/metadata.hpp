#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "lsfs/block_device.hpp"

namespace lsfs {

// ---------------------------------------------------------------------------
// On-disk tag word (32 bits, LittleFS-style field packing):
//
//   bit 31      : valid
//   bits 28..30 : type   (3 bits)
//   bits 20..27 : id     (8 bits)
//   bits 0..19  : length (20 bits, payload bytes)
//
// Each persisted record is the encoded tag word XORed with the previous raw
// tag word (the block revision word seeds the chain for the first record),
// followed by `length` payload bytes.
// ---------------------------------------------------------------------------

constexpr std::uint32_t TAG_VALID_BIT = 0x80000000u;
constexpr std::uint32_t TAG_TYPE_MASK = 0x70000000u;
constexpr unsigned TAG_TYPE_SHIFT = 28;
constexpr std::uint32_t TAG_ID_MASK = 0x0FF00000u;
constexpr unsigned TAG_ID_SHIFT = 20;
constexpr std::uint32_t TAG_LENGTH_MASK = 0x000FFFFFu;

enum TagType : std::uint8_t {
    TAG_UPSERT = 1,  // create/update a directory entry (payload = EntryRecord)
    TAG_DELETE = 2,  // delete an entry (payload = uint32 inode)
    TAG_CHAIN = 3,   // link to the next metadata-pair segment
    TAG_CRC = 7      // commit terminator carrying CRC-32C of the batch
};

struct Tag {
    std::uint8_t type = 0;
    std::uint8_t id = 0;
    std::vector<std::uint8_t> payload;
};

std::uint32_t makeRawTag(std::uint8_t type, std::uint8_t id,
                         std::uint32_t length);
std::uint8_t tagTypeOf(std::uint32_t raw);
std::uint8_t tagIdOf(std::uint32_t raw);
std::uint32_t tagLengthOf(std::uint32_t raw);

// Wrap-aware 32-bit revision comparison: returns true if `a` is newer than
// `b` under modulo-2^32 unsigned difference.
bool revNewer(std::uint32_t a, std::uint32_t b);
std::uint32_t revNext(std::uint32_t rev);

// Number of bytes occupied by one encoded record (header + payload).
std::uint32_t recordImageSize(const Tag& tag);

// Encode a commit batch: the data tags followed by a TAG_CRC record whose
// payload is the CRC-32C of the encoded data-record bytes.  `chainSeed` is
// the preceding raw 32-bit word (block rev for a fresh image, the previous
// CRC raw tag when appending to an existing log).
std::vector<std::uint8_t> encodeCommitBatch(const std::vector<Tag>& tags,
                                             std::uint32_t chainSeed);

// Total image size of a commit batch (independent of the XOR seed).
std::uint32_t commitBatchImageSize(const std::vector<Tag>& tags);

// Build a full metadata-block image: [rev u32 LE][commit batch].
std::vector<std::uint8_t> buildBlockImage(std::uint32_t rev,
                                         const std::vector<Tag>& tags);
std::uint32_t blockImageSize(std::uint32_t /*rev*/,
                             const std::vector<Tag>& tags);

Tag makeChainLinkTag(std::uint32_t pairBlock0, std::uint32_t pairBlock1);
bool parseChainLinkTag(const Tag& tag, std::uint32_t& block0,
                        std::uint32_t& block1);
Tag makeDeleteTag(std::uint8_t id, std::uint32_t inode);
bool parseDeleteTag(const Tag& tag, std::uint32_t& inode);

// Generic compaction fold used by the metadata engine when no domain policy is
// supplied: keep the newest tag per (type,id); TAG_DELETE removes the key.
std::vector<Tag> defaultFoldTags(const std::vector<Tag>& history);

struct ScannedBatch {
    std::vector<Tag> tags;  // data tags of the batch (CRC terminator excluded)
    std::uint32_t crc = 0;
    std::uint32_t startOffset = 0;
    std::uint32_t endOffset = 0;
};

struct BlockScan {
    std::uint32_t rev = 0xFFFFFFFFu;
    bool erased = true;
    bool readable = false;
    std::vector<ScannedBatch> batches;  // only CRC-verified closed batches
    std::uint32_t validEnd = 4;         // offset right after last valid batch
    std::uint32_t lastRawTag = 0;       // raw word of the last valid record
    bool tailErased = true;             // unused tail is all 0xFF
};

// Scan one metadata block, walking the XOR-chained records and verifying
// every commit CRC.  A torn/unclosed trailing commit is discarded.
BlockScan scanMetadataBlock(BlockDevice& dev, std::uint32_t block);

// One physical metadata pair (two blocks) that forms a single chain segment.
class MetaSegment {
public:
    MetaSegment(BlockDevice& dev, std::uint32_t block0, std::uint32_t block1,
                 std::uint32_t blockSize);

    int load();

    std::uint32_t pairBlock(int index) const { return pair_[index & 1]; }
    std::uint32_t block0() const { return pair_[0]; }
    std::uint32_t block1() const { return pair_[1]; }
    std::uint32_t rev() const { return rev_; }
    int activeIndex() const { return active_; }
    std::uint32_t activeBlock() const { return pair_[active_]; }
    std::uint32_t inactiveBlock() const { return pair_[1 - active_]; }
    std::uint32_t writeOffset() const { return offset_; }
    std::uint32_t lastRawTag() const { return last_raw_; }
    bool tornTail() const { return torn_tail_; }
    const std::vector<Tag>& appliedTags() const { return applied_; }

    // Append a CRC-closed commit batch to the active block.
    int appendCommit(const std::vector<Tag>& tags);

    // Erase the inactive block and write a compacted snapshot as a single
    // commit image with rev+1; atomically swaps the active block on success.
    int compactWrite(const std::vector<Tag>& snapshotTags);

    // Erase both pair blocks and initialize block0 with rev=1 carrying
    // initialTags as its first (snapshot) commit.
    int formatPair(const std::vector<Tag>& initialTags = {});

private:
    int writeImageAt(std::uint32_t block, std::uint32_t offset,
                     const std::vector<std::uint8_t>& image);
    void adoptScan(int index, const BlockScan& scan);

    BlockDevice& dev_;
    std::uint32_t pair_[2];
    std::uint32_t block_size_;

    std::uint32_t rev_ = 0;
    int active_ = 0;
    std::uint32_t offset_ = 4;
    std::uint32_t last_raw_ = 0;
    bool torn_tail_ = false;
    std::vector<Tag> applied_;
};

struct ChainConfig {
    std::uint32_t blockSize = 256;
    std::uint32_t watermarkBytes = 192;
};

using AllocBlockFn = std::function<int(std::uint32_t& block)>;
using FoldTagsFn = std::function<std::vector<Tag>(const std::vector<Tag>&)>;
using FreeBlockFn = std::function<void(std::uint32_t block)>;

// A chain of dual-block metadata pairs belonging to one directory.  The last
// segment is the active append target; earlier segments are frozen snapshots
// linked by TAG_CHAIN records.
class MetaChain {
public:
    MetaChain(BlockDevice& dev, ChainConfig config, AllocBlockFn allocator,
               FoldTagsFn fold, FreeBlockFn freeBlock = {});

    // Open an existing chain rooted at the given pair and follow links.
    int open(std::uint32_t headBlock0, std::uint32_t headBlock1);

    // Initialize a brand-new chain at an already allocated pair.
    int formatNew(std::uint32_t headBlock0, std::uint32_t headBlock1);

    // Append a commit, performing compaction and/or chain split as needed.
    int commit(const std::vector<Tag>& tags);

    const std::vector<std::unique_ptr<MetaSegment>>& segments() const {
        return segments_;
    }
    std::size_t segmentCount() const { return segments_.size(); }
    std::vector<std::pair<std::uint32_t, std::uint32_t>> pairBlocks() const;
    void collectTags(std::vector<Tag>& out) const;

private:
    // Fold the whole chain to its live state, repartition it into chained
    // pairs, publish via the head pair and reclaim superseded segments.
    int consolidate();
    std::vector<std::vector<Tag>> partitionGroups(
        const std::vector<Tag>& folded, std::uint32_t maxImageBytes) const;

    BlockDevice& dev_;
    ChainConfig config_;
    AllocBlockFn allocator_;
    FoldTagsFn fold_;
    FreeBlockFn free_block_;
    std::vector<std::unique_ptr<MetaSegment>> segments_;
};

}  // namespace lsfs
