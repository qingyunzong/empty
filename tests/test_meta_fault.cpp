#include <memory>
#include <vector>

#include "lsfs/metadata.hpp"

#include "test_framework.hpp"
#include "test_util.hpp"

using namespace lsfs;
using namespace lsfs_test;

namespace {

AllocBlockFn testAlloc(BlockAllocator& alloc) {
    return [&alloc](std::uint32_t& block) { return alloc.allocate(block); };
}

std::vector<std::uint8_t> payloadBytes(std::uint8_t fill, std::size_t n) {
    return std::vector<std::uint8_t>(n, fill);
}

std::vector<std::uint8_t> entryIds(const MetaChain& chain) {
    std::vector<Tag> tags;
    chain.collectTags(tags);
    std::vector<std::uint8_t> ids;
    for (const Tag& tag : tags) {
        if (tag.type == TAG_CHAIN || tag.type == TAG_CRC) continue;
        ids.push_back(tag.id);
    }
    return ids;
}

struct MetaFixture {
    std::uint32_t blockSize = 128;
    std::uint32_t blockCount = 64;
    std::unique_ptr<MemoryBlockDevice> dev;
    std::unique_ptr<FaultBlockDevice> fault;
    std::unique_ptr<BlockAllocator> alloc;
    std::unique_ptr<MetaChain> chain;
    ChainConfig cfg;

    void init(std::uint32_t bs, std::uint32_t bc, std::uint32_t watermark) {
        blockSize = bs;
        blockCount = bc;
        dev = makeDevice(bs, bc);
        fault = std::make_unique<FaultBlockDevice>(*dev);
        alloc = std::make_unique<BlockAllocator>(bc);
        alloc->reset(bc, {0u, 1u});  // root pair occupies blocks 0/1
        cfg.blockSize = bs;
        cfg.watermarkBytes = watermark;
        chain = std::make_unique<MetaChain>(*fault, cfg, testAlloc(*alloc),
                                            defaultFoldTags,
                                            [this](std::uint32_t block) {
                                                alloc->free(block);
                                            });
    }

    MetaChain verifyChain() {
        return MetaChain(*dev, cfg, AllocBlockFn{}, defaultFoldTags);
    }
};

}  // namespace

// Every byte of a single commit batch is cut; the previous closed commit must
// survive and the torn batch must be discarded.
TEST_CASE(meta_commit_every_byte_cut) {
    constexpr std::uint32_t BS = 128;
    constexpr std::uint32_t BC = 64;
    constexpr std::uint32_t PAYLOAD = 12;

    std::uint32_t streamLength = 0;
    {
        MetaFixture fx;
        fx.init(BS, BC, BS);  // watermark at block end: no compaction
        CHECK_EQ(fx.chain->formatNew(0, 1), LSFS_OK);
        Tag base{TAG_UPSERT, 1, payloadBytes(0xAA, PAYLOAD)};
        CHECK_EQ(fx.chain->commit({base}), LSFS_OK);
        fx.fault->resetProgramCount();
        Tag target{TAG_UPSERT, 2, payloadBytes(0xBB, PAYLOAD)};
        CHECK_EQ(fx.chain->commit({target}), LSFS_OK);
        streamLength = static_cast<std::uint32_t>(fx.fault->programmedBytes());
    }
    // target batch = (4+12) data record + 8 CRC record = 24 bytes.
    CHECK_EQ(streamLength, 24u);

    for (std::uint32_t k = 0; k <= streamLength; ++k) {
        MetaFixture fx;
        fx.init(BS, BC, BS);
        CHECK_EQ(fx.chain->formatNew(0, 1), LSFS_OK);
        Tag base{TAG_UPSERT, 1, payloadBytes(0xAA, PAYLOAD)};
        CHECK_EQ(fx.chain->commit({base}), LSFS_OK);

        fx.fault->armCutAtBytes(k);
        bool crashed = false;
        try {
            Tag target{TAG_UPSERT, 2, payloadBytes(0xBB, PAYLOAD)};
            int rc = fx.chain->commit({target});
            CHECK_EQ(rc, LSFS_OK);
        } catch (const PowerLoss&) {
            crashed = true;
        }
        CHECK_EQ(crashed, k < streamLength);

        MetaChain verify = fx.verifyChain();
        CHECK_EQ(verify.open(0, 1), LSFS_OK);
        CHECK_EQ(verify.segmentCount(), 1u);
        const std::vector<std::uint8_t> ids = entryIds(verify);
        const std::vector<std::uint8_t> expectedCrashed{1};
        const std::vector<std::uint8_t> expectedComplete{1, 2};
        if (k < streamLength) {
            CHECK_EQ(ids, expectedCrashed);
        } else {
            CHECK_EQ(ids, expectedComplete);
        }
    }
    std::printf("    commit matrix: %u cut positions verified\n",
                streamLength + 1);
}

// Every byte of a compaction image write is cut.  A torn compaction must fall
// back to the old-generation block with the full pre-compaction log.
TEST_CASE(meta_compaction_every_byte_cut) {
    constexpr std::uint32_t BS = 64;
    constexpr std::uint32_t BC = 32;
    constexpr std::uint32_t WATERMARK = 24;
    // Compact image for one 4-byte tag: 4 rev + 8 record + 8 CRC = 20.
    constexpr std::uint32_t COMPACT_IMAGE = 20;

    for (std::uint32_t k = 0; k <= COMPACT_IMAGE; ++k) {
        MetaFixture fx;
        fx.init(BS, BC, WATERMARK);
        CHECK_EQ(fx.chain->formatNew(0, 1), LSFS_OK);
        Tag first{TAG_UPSERT, 1, payloadBytes(0x11, 4)};
        CHECK_EQ(fx.chain->commit({first}), LSFS_OK);  // offset 12 -> 28

        fx.fault->armSingleCallPrefix(k);
        bool crashed = false;
        try {
            Tag second{TAG_UPSERT, 2, payloadBytes(0x22, 4)};
            int rc = fx.chain->commit({second});  // triggers compaction
            CHECK_EQ(rc, LSFS_OK);
        } catch (const PowerLoss&) {
            crashed = true;
        }
        CHECK_EQ(crashed, k < COMPACT_IMAGE);

        MetaChain verify = fx.verifyChain();
        CHECK_EQ(verify.open(0, 1), LSFS_OK);
        CHECK_EQ(verify.segmentCount(), 1u);
        const std::vector<std::uint8_t> ids = entryIds(verify);
        const std::vector<std::uint8_t> compactCrashedIds{1};
        const std::vector<std::uint8_t> compactCompleteIds{1, 2};
        if (k < COMPACT_IMAGE) {
            // Old active block (rev 1) survives with only the first tag.
            CHECK_EQ(ids, compactCrashedIds);
        } else {
            // Compaction landed (rev 2 snapshot of tag 1) and tag 2 appended.
            CHECK_EQ(ids, compactCompleteIds);
            CHECK_EQ(verify.segments().back()->rev(), 2u);
        }
    }
    std::printf("    compaction matrix: %u cut positions verified\n",
                COMPACT_IMAGE + 1);
}

// Force a split (folded image > half block) and cut at every byte of the
// whole split-triggering commit stream (new pair images, decisive chain
// switch rewrite, trailing delta append).
TEST_CASE(meta_split_every_byte_cut) {
    constexpr std::uint32_t BS = 128;
    constexpr std::uint32_t BC = 64;
    constexpr std::uint32_t WATERMARK = 64;
    constexpr std::size_t PAYLOAD = 20;

    auto makeTag = [](std::uint8_t id, std::uint8_t fill) {
        return Tag{TAG_UPSERT, id, payloadBytes(fill, PAYLOAD)};
    };

    std::uint32_t streamLength = 0;
    {
        MetaFixture fx;
        fx.init(BS, BC, WATERMARK);
        CHECK_EQ(fx.chain->formatNew(0, 1), LSFS_OK);
        CHECK_EQ(fx.chain->commit({makeTag(1, 0x10)}), LSFS_OK);
        CHECK_EQ(fx.chain->commit({makeTag(2, 0x20)}), LSFS_OK);
        CHECK_EQ(fx.chain->commit({makeTag(3, 0x30)}), LSFS_OK);
        fx.fault->resetProgramCount();
        CHECK_EQ(fx.chain->commit({makeTag(4, 0x40)}), LSFS_OK);
        streamLength =
            static_cast<std::uint32_t>(fx.fault->programmedBytes());
        CHECK(fx.chain->segmentCount() >= 2u);  // split happened
    }
    // 36 (new pair snapshot of tag3) + 72 (current pair group0+link)
    // + 32 (tag4 append) = 140.
    CHECK_EQ(streamLength, 140u);

    for (std::uint32_t k = 0; k <= streamLength; ++k) {
        MetaFixture fx;
        fx.init(BS, BC, WATERMARK);
        CHECK_EQ(fx.chain->formatNew(0, 1), LSFS_OK);
        CHECK_EQ(fx.chain->commit({makeTag(1, 0x10)}), LSFS_OK);
        CHECK_EQ(fx.chain->commit({makeTag(2, 0x20)}), LSFS_OK);
        CHECK_EQ(fx.chain->commit({makeTag(3, 0x30)}), LSFS_OK);

        fx.fault->armCutAtBytes(k);
        bool crashed = false;
        try {
            int rc = fx.chain->commit({makeTag(4, 0x40)});
            CHECK_EQ(rc, LSFS_OK);
        } catch (const PowerLoss&) {
            crashed = true;
        }
        CHECK_EQ(crashed, k < streamLength);

        MetaChain verify = fx.verifyChain();
        CHECK_EQ(verify.open(0, 1), LSFS_OK);
        const std::vector<std::uint8_t> ids = entryIds(verify);
        const std::vector<std::uint8_t> splitPrefixIds{1, 2, 3};
        const std::vector<std::uint8_t> splitCompleteIds{1, 2, 3, 4};

        if (k < 108u) {
            // Cut before/during the decisive current-pair rewrite: the old
            // pair generation is authoritative and no chain is visible.
            CHECK_EQ(verify.segmentCount(), 1u);
            CHECK_EQ(ids, splitPrefixIds);
        } else if (k < streamLength) {
            // Split is committed but the tag-4 append is torn: full chain,
            // pre-tag4 logical state.
            CHECK_EQ(verify.segmentCount(), 2u);
            CHECK_EQ(ids, splitPrefixIds);
        } else {
            CHECK_EQ(verify.segmentCount(), 2u);
            CHECK_EQ(ids, splitCompleteIds);
        }

        // Every pair block in the recovered chain must be in range and the
        // two blocks of each pair must be distinct.
        for (const auto& pair : verify.pairBlocks()) {
            CHECK(pair.first < BC);
            CHECK(pair.second < BC);
            CHECK_NE(pair.first, pair.second);
        }
    }
    std::printf("    split matrix: %u cut positions verified\n",
                streamLength + 1);
}

// A clean successful split leaves a usable chain: all tags readable in order
// and every pair block reachable exactly as allocated.
TEST_CASE(meta_split_clean_structure) {
    constexpr std::uint32_t BS = 128;
    constexpr std::uint32_t BC = 64;
    MetaFixture fx;
    fx.init(BS, BC, 64);
    CHECK_EQ(fx.chain->formatNew(0, 1), LSFS_OK);
    for (std::uint8_t id = 1; id <= 8; ++id) {
        Tag tag{TAG_UPSERT, id, payloadBytes(static_cast<std::uint8_t>(id * 7), 20)};
        CHECK_EQ(fx.chain->commit({tag}), LSFS_OK);
    }
    CHECK(fx.chain->segmentCount() >= 2u);

    MetaChain verify = fx.verifyChain();
    CHECK_EQ(verify.open(0, 1), LSFS_OK);
    CHECK_EQ(verify.segmentCount(), fx.chain->segmentCount());
    const std::vector<std::uint8_t> ids = entryIds(verify);
    CHECK_EQ(ids.size(), 8u);
    for (std::uint8_t id = 1; id <= 8; ++id) CHECK_EQ(ids[id - 1], id);

    const auto pairs = verify.pairBlocks();
    std::set<std::uint32_t> allBlocks;
    for (const auto& pair : pairs) {
        CHECK(allBlocks.insert(pair.first).second);
        CHECK(allBlocks.insert(pair.second).second);
    }
    CHECK_EQ(fx.alloc->usedCount(), static_cast<std::uint32_t>(allBlocks.size()));
}

LSFS_TEST_MAIN()
