#include "lsfs/metadata.hpp"

#include <algorithm>
#include <cstring>
#include <map>
#include <set>
#include <utility>

#include "lsfs/crc32c.hpp"

namespace lsfs {

std::uint32_t makeRawTag(std::uint8_t type, std::uint8_t id,
                         std::uint32_t length) {
    return TAG_VALID_BIT |
           (static_cast<std::uint32_t>(type) << TAG_TYPE_SHIFT &
            TAG_TYPE_MASK) |
           (static_cast<std::uint32_t>(id) << TAG_ID_SHIFT & TAG_ID_MASK) |
           (length & TAG_LENGTH_MASK);
}

std::uint8_t tagTypeOf(std::uint32_t raw) {
    return static_cast<std::uint8_t>((raw & TAG_TYPE_MASK) >> TAG_TYPE_SHIFT);
}

std::uint8_t tagIdOf(std::uint32_t raw) {
    return static_cast<std::uint8_t>((raw & TAG_ID_MASK) >> TAG_ID_SHIFT);
}

std::uint32_t tagLengthOf(std::uint32_t raw) {
    return raw & TAG_LENGTH_MASK;
}

bool revNewer(std::uint32_t a, std::uint32_t b) {
    // Modulo-2^32 difference in (0, 2^31) means a is ahead of b.
    return static_cast<std::int32_t>(a - b) > 0;
}

std::uint32_t revNext(std::uint32_t rev) { return rev + 1u; }

std::uint32_t recordImageSize(const Tag& tag) {
    return 4u + static_cast<std::uint32_t>(tag.payload.size());
}

namespace {

class TagStreamEncoder {
public:
    explicit TagStreamEncoder(std::uint32_t seed) : previous_(seed) {}

    void encode(const Tag& tag, std::vector<std::uint8_t>& out) {
        const std::uint32_t raw =
            makeRawTag(tag.type, tag.id,
                       static_cast<std::uint32_t>(tag.payload.size()));
        const std::uint32_t encoded = raw ^ previous_;
        const std::size_t at = out.size();
        out.resize(at + 4 + tag.payload.size());
        putU32(out.data() + at, encoded);
        if (!tag.payload.empty()) {
            std::memcpy(out.data() + at + 4, tag.payload.data(),
                        tag.payload.size());
        }
        previous_ = raw;
    }

private:
    std::uint32_t previous_;
};

}  // namespace

std::uint32_t commitBatchImageSize(const std::vector<Tag>& tags) {
    std::uint32_t size = 0;
    for (const Tag& tag : tags) size += recordImageSize(tag);
    size += recordImageSize(Tag{TAG_CRC, 0, std::vector<std::uint8_t>(4, 0)});
    return size;
}

std::vector<std::uint8_t> encodeCommitBatch(const std::vector<Tag>& tags,
                                            std::uint32_t chainSeed) {
    std::vector<std::uint8_t> data_bytes;
    data_bytes.reserve(commitBatchImageSize(tags) - 8u);

    TagStreamEncoder encoder(chainSeed);
    for (const Tag& tag : tags) encoder.encode(tag, data_bytes);

    const std::uint32_t crc = crc32c(data_bytes);
    Tag crc_tag;
    crc_tag.type = TAG_CRC;
    crc_tag.id = 0;
    crc_tag.payload.resize(4);
    putU32(crc_tag.payload.data(), crc);

    std::vector<std::uint8_t> image = std::move(data_bytes);
    encoder.encode(crc_tag, image);
    return image;
}

std::uint32_t blockImageSize(std::uint32_t /*rev*/,
                             const std::vector<Tag>& tags) {
    return 4u + commitBatchImageSize(tags);
}

std::vector<std::uint8_t> buildBlockImage(std::uint32_t rev,
                                          const std::vector<Tag>& tags) {
    std::vector<std::uint8_t> image;
    image.reserve(blockImageSize(rev, tags));
    image.resize(4);
    putU32(image.data(), rev);
    std::vector<std::uint8_t> batch = encodeCommitBatch(tags, rev);
    image.insert(image.end(), batch.begin(), batch.end());
    return image;
}

Tag makeChainLinkTag(std::uint32_t pairBlock0, std::uint32_t pairBlock1) {
    Tag tag;
    tag.type = TAG_CHAIN;
    tag.id = 0;
    tag.payload.resize(8);
    putU32(tag.payload.data() + 0, pairBlock0);
    putU32(tag.payload.data() + 4, pairBlock1);
    return tag;
}

bool parseChainLinkTag(const Tag& tag, std::uint32_t& block0,
                       std::uint32_t& block1) {
    if (tag.type != TAG_CHAIN || tag.payload.size() != 8) return false;
    block0 = getU32(tag.payload.data() + 0);
    block1 = getU32(tag.payload.data() + 4);
    return true;
}

Tag makeDeleteTag(std::uint8_t id, std::uint32_t inode) {
    Tag tag;
    tag.type = TAG_DELETE;
    tag.id = id;
    tag.payload.resize(4);
    putU32(tag.payload.data(), inode);
    return tag;
}

bool parseDeleteTag(const Tag& tag, std::uint32_t& inode) {
    if (tag.type != TAG_DELETE || tag.payload.size() != 4) return false;
    inode = getU32(tag.payload.data());
    return true;
}

std::vector<Tag> defaultFoldTags(const std::vector<Tag>& history) {
    std::map<std::uint64_t, Tag> latest;
    std::vector<std::uint64_t> order;
    for (const Tag& tag : history) {
        const std::uint64_t key =
            (static_cast<std::uint64_t>(tag.type) << 8) | tag.id;
        if (tag.type == TAG_DELETE) {
            latest.erase(key);
            continue;
        }
        if (latest.find(key) == latest.end()) order.push_back(key);
        latest[key] = tag;
    }
    std::vector<Tag> folded;
    folded.reserve(order.size());
    for (std::uint64_t key : order) folded.push_back(latest[key]);
    return folded;
}

BlockScan scanMetadataBlock(BlockDevice& dev, std::uint32_t block) {
    BlockScan scan;
    const std::uint32_t bs = dev.blockSize();
    std::vector<std::uint8_t> buffer(bs);
    if (dev.read(block, 0, buffer.data(), bs) != LSFS_OK) {
        return scan;
    }
    scan.readable = true;
    scan.rev = getU32(buffer.data() + 0);

    bool all_ff = true;
    for (std::uint8_t byte : buffer) {
        if (byte != 0xFFu) {
            all_ff = false;
            break;
        }
    }
    scan.erased = all_ff;
    if (scan.erased) {
        scan.validEnd = 4;
        scan.tailErased = true;
        return scan;
    }

    std::uint32_t previousRaw = scan.rev;
    std::uint32_t pos = 4;
    ScannedBatch current;
    current.startOffset = 4;
    std::vector<std::uint8_t> batchEncoded;

    auto stop_scan = [&]() {
        // A torn/unclosed commit or a bad CRC: keep everything already closed.
    };
    (void)stop_scan;

    while (pos < bs) {
        if (bs - pos < 4) break;  // truncated tag header

        const std::uint32_t encoded = getU32(buffer.data() + pos);
        const std::uint32_t raw = encoded ^ previousRaw;
        if ((raw & TAG_VALID_BIT) == 0) break;  // erased/garbage tail

        const std::uint8_t type = tagTypeOf(raw);
        const std::uint8_t id = tagIdOf(raw);
        const std::uint32_t length = tagLengthOf(raw);
        const std::uint32_t headerEnd = pos + 4;
        if (length > bs - headerEnd) break;  // truncated payload
        const std::uint32_t recordEnd = headerEnd + length;

        if (type == TAG_CRC) {
            if (length != 4) break;
            const std::uint32_t expected = getU32(buffer.data() + headerEnd);
            const std::uint32_t actual = crc32c(batchEncoded);
            if (expected != actual) break;  // torn commit: discard the batch

            current.crc = expected;
            current.endOffset = recordEnd;
            scan.batches.push_back(std::move(current));
            scan.validEnd = recordEnd;
            scan.lastRawTag = raw;

            current = ScannedBatch{};
            current.startOffset = recordEnd;
            batchEncoded.clear();
            previousRaw = raw;
            pos = recordEnd;
            continue;
        }

        Tag tag;
        tag.type = type;
        tag.id = id;
        if (length > 0) {
            tag.payload.assign(buffer.begin() + headerEnd,
                               buffer.begin() + recordEnd);
        }
        current.tags.push_back(std::move(tag));
        batchEncoded.insert(batchEncoded.end(), buffer.begin() + pos,
                            buffer.begin() + recordEnd);
        previousRaw = raw;
        pos = recordEnd;
    }

    scan.lastRawTag = scan.batches.empty() ? 0 : scan.lastRawTag;
    bool tail_ff = true;
    for (std::uint32_t i = scan.validEnd; i < bs; ++i) {
        if (buffer[i] != 0xFFu) {
            tail_ff = false;
            break;
        }
    }
    scan.tailErased = tail_ff;
    return scan;
}

MetaSegment::MetaSegment(BlockDevice& dev, std::uint32_t block0,
                         std::uint32_t block1, std::uint32_t blockSize)
    : dev_(dev), pair_{block0, block1}, block_size_(blockSize) {}

int MetaSegment::writeImageAt(std::uint32_t block, std::uint32_t offset,
                              const std::vector<std::uint8_t>& image) {
    if (offset + image.size() > block_size_) return LSFS_E_NOSPC;
    return dev_.program(block, offset, image.data(),
                        static_cast<std::uint32_t>(image.size()));
}

void MetaSegment::adoptScan(int index, const BlockScan& scan) {
    active_ = index;
    rev_ = scan.rev;
    offset_ = scan.validEnd;
    last_raw_ = scan.lastRawTag;
    torn_tail_ = !scan.tailErased;
    applied_.clear();
    for (const ScannedBatch& batch : scan.batches) {
        for (const Tag& tag : batch.tags) applied_.push_back(tag);
    }
}

int MetaSegment::load() {
    BlockScan scans[2] = {
        scanMetadataBlock(dev_, pair_[0]),
        scanMetadataBlock(dev_, pair_[1]),
    };

    int winner = -1;
    for (int i = 0; i < 2; ++i) {
        if (scans[i].batches.empty()) continue;
        if (winner < 0 || revNewer(scans[i].rev, scans[winner].rev) ||
            (scans[i].rev == scans[winner].rev &&
             scans[i].validEnd > scans[winner].validEnd)) {
            winner = i;
        }
    }
    if (winner < 0) return LSFS_E_CORRUPT;

    adoptScan(winner, scans[winner]);
    return LSFS_OK;
}

int MetaSegment::appendCommit(const std::vector<Tag>& tags) {
    const std::vector<std::uint8_t> batch =
        encodeCommitBatch(tags, last_raw_);
    if (offset_ + batch.size() > block_size_) return LSFS_E_NOSPC;
    int rc = writeImageAt(activeBlock(), offset_, batch);
    if (rc != LSFS_OK) return rc;

    offset_ += static_cast<std::uint32_t>(batch.size());
    last_raw_ = makeRawTag(TAG_CRC, 0, 4);
    torn_tail_ = false;
    applied_.insert(applied_.end(), tags.begin(), tags.end());
    return LSFS_OK;
}

int MetaSegment::compactWrite(const std::vector<Tag>& snapshotTags) {
    const std::uint32_t new_rev = revNext(rev_);
    const std::uint32_t target = inactiveBlock();
    int rc = dev_.erase(target);
    if (rc != LSFS_OK) return rc;

    const std::vector<std::uint8_t> image =
        buildBlockImage(new_rev, snapshotTags);
    if (image.size() > block_size_) return LSFS_E_NOSPC;
    rc = writeImageAt(target, 0, image);
    if (rc != LSFS_OK) return rc;

    active_ = 1 - active_;
    rev_ = new_rev;
    offset_ = static_cast<std::uint32_t>(image.size());
    last_raw_ = makeRawTag(TAG_CRC, 0, 4);
    torn_tail_ = false;
    applied_ = snapshotTags;
    return LSFS_OK;
}

int MetaSegment::formatPair(const std::vector<Tag>& initialTags) {
    for (std::uint32_t block : pair_) {
        int rc = dev_.erase(block);
        if (rc != LSFS_OK) return rc;
    }
    const std::vector<std::uint8_t> image =
        buildBlockImage(1, initialTags);
    if (image.size() > block_size_) return LSFS_E_NOSPC;
    int rc = writeImageAt(pair_[0], 0, image);
    if (rc != LSFS_OK) return rc;

    active_ = 0;
    rev_ = 1;
    offset_ = static_cast<std::uint32_t>(image.size());
    last_raw_ = makeRawTag(TAG_CRC, 0, 4);
    torn_tail_ = false;
    applied_ = initialTags;
    return LSFS_OK;
}

MetaChain::MetaChain(BlockDevice& dev, ChainConfig config,
                     AllocBlockFn allocator, FoldTagsFn fold,
                     FreeBlockFn freeBlock)
    : dev_(dev), config_(config), allocator_(std::move(allocator)),
      fold_(std::move(fold)), free_block_(std::move(freeBlock)) {
    if (!fold_) fold_ = defaultFoldTags;
}

int MetaChain::open(std::uint32_t headBlock0, std::uint32_t headBlock1) {
    segments_.clear();
    std::set<std::pair<std::uint32_t, std::uint32_t>> visited;
    std::uint32_t b0 = headBlock0;
    std::uint32_t b1 = headBlock1;

    while (true) {
        if (!visited.insert({b0, b1}).second) return LSFS_E_CORRUPT;
        auto segment =
            std::make_unique<MetaSegment>(dev_, b0, b1, config_.blockSize);
        int rc = segment->load();
        if (rc != LSFS_OK) return rc;

        std::uint32_t next0 = 0;
        std::uint32_t next1 = 0;
        bool has_link = false;
        for (const Tag& tag : segment->appliedTags()) {
            std::uint32_t l0, l1;
            if (parseChainLinkTag(tag, l0, l1)) {
                next0 = l0;
                next1 = l1;
                has_link = true;
            }
        }

        segments_.push_back(std::move(segment));
        if (!has_link) break;
        b0 = next0;
        b1 = next1;
        if (segments_.size() > config_.blockSize) return LSFS_E_CORRUPT;
    }
    return LSFS_OK;
}

int MetaChain::formatNew(std::uint32_t headBlock0,
                         std::uint32_t headBlock1) {
    segments_.clear();
    auto segment = std::make_unique<MetaSegment>(
        dev_, headBlock0, headBlock1, config_.blockSize);
    int rc = segment->formatPair({});
    if (rc != LSFS_OK) return rc;
    segments_.push_back(std::move(segment));
    return LSFS_OK;
}

std::vector<std::pair<std::uint32_t, std::uint32_t>> MetaChain::pairBlocks()
    const {
    std::vector<std::pair<std::uint32_t, std::uint32_t>> pairs;
    pairs.reserve(segments_.size());
    for (const auto& segment : segments_) {
        pairs.emplace_back(segment->block0(), segment->block1());
    }
    return pairs;
}

void MetaChain::collectTags(std::vector<Tag>& out) const {
    for (const auto& segment : segments_) {
        out.insert(out.end(), segment->appliedTags().begin(),
                   segment->appliedTags().end());
    }
}

std::vector<std::vector<Tag>> MetaChain::partitionGroups(
    const std::vector<Tag>& folded, std::uint32_t maxImageBytes) const {
    std::vector<std::vector<Tag>> groups;
    std::vector<Tag> current;
    auto fits = [&](const std::vector<Tag>& group) {
        return blockImageSize(/*rev=*/1, group) <= maxImageBytes;
    };
    for (const Tag& tag : folded) {
        std::vector<Tag> candidate = current;
        candidate.push_back(tag);
        if (fits(candidate) || current.empty()) {
            current = std::move(candidate);
        } else {
            groups.push_back(std::move(current));
            current.clear();
            current.push_back(tag);
        }
    }
    if (!current.empty()) groups.push_back(std::move(current));
    return groups;
}

int MetaChain::commit(const std::vector<Tag>& tags) {
    const std::uint32_t need = commitBatchImageSize(tags);

    for (int attempt = 0; attempt < 4; ++attempt) {
        MetaSegment& tail = *segments_.back();
        const bool fits =
            tail.writeOffset() + need <= config_.blockSize;
        const bool overWatermark =
            tail.writeOffset() > config_.watermarkBytes;
        if (fits && !overWatermark && !tail.tornTail()) {
            return tail.appendCommit(tags);
        }
        int rc = consolidate();
        if (rc != LSFS_OK) return rc;
    }

    MetaSegment& tail = *segments_.back();
    if (tail.writeOffset() + need > config_.blockSize) return LSFS_E_NOSPC;
    return tail.appendCommit(tags);
}

int MetaChain::consolidate() {
    // Fold the ENTIRE chain in replay order.  The domain fold applies
    // supersession and deletes across segments, so the result is exactly the
    // current live logical state with all stale tags removed.
    std::vector<Tag> history;
    collectTags(history);
    std::vector<Tag> live = fold_(history);

    // Repartition the live state into groups whose snapshot fits half a block
    // (the mandated split threshold).  Every group becomes one dual-block
    // pair; group 0 reuses the chain head pair.
    const std::uint32_t half = config_.blockSize / 2;
    std::vector<std::vector<Tag>> groups = partitionGroups(live, half);
    if (groups.empty()) groups.emplace_back();

    const std::size_t newPairCount = groups.size() - 1;
    std::vector<std::pair<std::uint32_t, std::uint32_t>> newPairs(newPairCount);
    for (std::size_t j = 0; j < newPairCount; ++j) {
        std::uint32_t b0 = 0;
        std::uint32_t b1 = 0;
        int rc = allocator_(b0);
        if (rc != LSFS_OK) return rc;
        rc = allocator_(b1);
        if (rc != LSFS_OK) return rc;
        newPairs[j] = {b0, b1};
    }

    // Write the new non-head pairs first.  They are unreferenced until the
    // head pair's decisive rewrite commits the new chain, so a crash here
    // leaves the old chain fully authoritative (orphans are reclaimed on
    // mount by reachability-based allocation).
    std::vector<std::unique_ptr<MetaSegment>> newSegments;
    newSegments.reserve(newPairCount);
    for (std::size_t j = 0; j < newPairCount; ++j) {
        std::vector<Tag> groupTags = groups[j + 1];
        if (j + 1 < newPairCount) {
            groupTags.push_back(
                makeChainLinkTag(newPairs[j + 1].first,
                                 newPairs[j + 1].second));
        }
        auto segment = std::make_unique<MetaSegment>(
            dev_, newPairs[j].first, newPairs[j].second,
            config_.blockSize);
        int rc = segment->formatPair(groupTags);
        if (rc != LSFS_OK) return rc;
        newSegments.push_back(std::move(segment));
    }

    // Decisive switch: rewrite the chain head pair with group 0 and its link
    // to the first new pair (rev increments, the other block is erased).
    std::vector<Tag> headTags = groups[0];
    if (groups.size() > 1) {
        headTags.push_back(
            makeChainLinkTag(newPairs[0].first, newPairs[0].second));
    }
    int rc = segments_[0]->compactWrite(headTags);
    if (rc != LSFS_OK) return rc;

    // Snapshot the superseded extra segment pairs before replacing the vector.
    std::vector<std::pair<std::uint32_t, std::uint32_t>> oldExtraPairs;
    for (std::size_t k = 1; k < segments_.size(); ++k) {
        oldExtraPairs.emplace_back(segments_[k]->block0(),
                                   segments_[k]->block1());
    }

    auto head = std::move(segments_[0]);
    segments_.clear();
    segments_.push_back(std::move(head));
    for (auto& segment : newSegments) {
        segments_.push_back(std::move(segment));
    }

    // Reclaim the old chain segments.  This is RAM allocator bookkeeping;
    // after a crash the mount-time reachability rebuild reclaims them anyway.
    if (free_block_) {
        for (const auto& pair : oldExtraPairs) {
            free_block_(pair.first);
            free_block_(pair.second);
        }
    }
    return LSFS_OK;
}

}  // namespace lsfs
