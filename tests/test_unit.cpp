#include <algorithm>
#include <cstring>
#include <vector>

#include "lsfs/crc32c.hpp"
#include "lsfs/ctz.hpp"

#include "test_framework.hpp"
#include "test_util.hpp"

using namespace lsfs;
using namespace lsfs_test;

TEST_CASE(crc32c_known_vector) {
    const char* text = "123456789";
    CHECK_EQ(crc32c(text, std::strlen(text)), 0xE3069283u);

    Crc32C crc;
    crc.update("1234", 4);
    crc.update("56789", 5);
    CHECK_EQ(crc.finalize(), 0xE3069283u);

    CHECK_EQ(crc32c(nullptr, 0), 0u);
}

TEST_CASE(tag_word_codec_roundtrip) {
    for (std::uint8_t type = 0; type < 8; ++type) {
        for (std::uint8_t id = 0; id < 255; id += 7) {
            const std::uint32_t length = 0x000FFFFFu;
            const std::uint32_t raw = makeRawTag(type, id, length);
            CHECK((raw & TAG_VALID_BIT) != 0);
            CHECK_EQ(tagTypeOf(raw), type);
            CHECK_EQ(tagIdOf(raw), id);
            CHECK_EQ(tagLengthOf(raw), length);
        }
    }
    const std::uint32_t raw = makeRawTag(TAG_CRC, 0, 4);
    CHECK_EQ(tagTypeOf(raw), static_cast<std::uint8_t>(TAG_CRC));
    CHECK_EQ(tagLengthOf(raw), 4u);
}

TEST_CASE(ctz_formula_matches_spec) {
    CHECK_EQ(ctz::ctz32(1), 0);
    CHECK_EQ(ctz::ctz32(2), 1);
    CHECK_EQ(ctz::ctz32(3), 0);
    CHECK_EQ(ctz::ctz32(4), 2);
    CHECK_EQ(ctz::ctz32(6), 1);
    CHECK_EQ(ctz::ctz32(128), 7);

    CHECK_EQ(ctz::pointerCount(0), 0u);
    CHECK_EQ(ctz::pointerCount(1), 1u);
    CHECK_EQ(ctz::pointerCount(2), 2u);
    CHECK_EQ(ctz::pointerCount(4), 3u);
    CHECK_EQ(ctz::pointerCount(6), 2u);
    CHECK_EQ(ctz::pointerCount(8), 4u);

    // n=4 pointers must be 3, 2, 0 for j=0,1,2.
    CHECK_EQ(ctz::targetOrdinal(4, 0), 3u);
    CHECK_EQ(ctz::targetOrdinal(4, 1), 2u);
    CHECK_EQ(ctz::targetOrdinal(4, 2), 0u);
    // n=2 pointers: 1, 0.
    CHECK_EQ(ctz::targetOrdinal(2, 0), 1u);
    CHECK_EQ(ctz::targetOrdinal(2, 1), 0u);
}

TEST_CASE(ctz_cumulative_capacity_matches_direct_sum) {
    for (std::uint32_t bs : {64u, 128u, 256u, 512u}) {
        std::uint64_t direct = 0;
        for (std::uint32_t k = 0; k < 200; ++k) {
            CHECK_EQ(ctz::cumulativeDataBytes(k, bs), direct);
            direct += ctz::dataCapacity(k, bs);
        }
        CHECK(ctz::cumulativeDataBytes(200, bs) == direct);
    }
}

TEST_CASE(ctz_offset_to_ordinal_property) {
    Rng rng(777);
    for (std::uint32_t bs : {64u, 128u, 256u}) {
        for (std::uint32_t n : {1u, 2u, 3u, 7u, 8u, 15u, 16u, 31u, 32u,
                                63u, 64u, 100u}) {
            const std::uint64_t total = ctz::cumulativeDataBytes(n, bs);
            std::vector<std::uint64_t> offsets;
            for (std::uint32_t o = 0; o < std::min<std::uint64_t>(total, 400);
                 ++o) {
                offsets.push_back(o);
            }
            for (int trial = 0; trial < 60; ++trial) {
                offsets.push_back(rng.nextU32() % total);
            }
            for (std::uint64_t off : offsets) {
                const std::uint32_t ordinal =
                    ctz::ordinalForOffset(off, bs, n - 1);
                CHECK(ordinal < n);
                CHECK(ctz::cumulativeDataBytes(ordinal, bs) <= off);
                CHECK(off < ctz::cumulativeDataBytes(ordinal + 1, bs));
            }
        }
    }
}

// Build a synthetic CTZ chain directly on a memory device using the exact
// on-disk layout and verify byte addressing + O(log N) hop bounds.
TEST_CASE(ctz_synthetic_chain_byte_lookup) {
    const std::uint32_t bs = 128;
    const std::uint32_t bc = 512;
    const std::uint32_t nBlocks = 128;  // ordinals 0..127
    auto device = makeDevice(bs, bc);
    Rng rng(4242);

    std::vector<std::uint32_t> physical(nBlocks);
    std::vector<std::vector<std::uint8_t>> content(nBlocks);
    for (std::uint32_t n = 0; n < nBlocks; ++n) {
        physical[n] = n;  // use blocks 0..127 as data blocks
        const std::uint32_t headerLen = ctz::headerBytes(n);
        const std::uint32_t cap = ctz::dataCapacity(n, bs);
        content[n] = rng.bytes(cap);

        std::vector<std::uint8_t> image(bs, 0xFF);
        if (n > 0) {
            const std::uint32_t count = ctz::pointerCount(n);
            for (std::uint32_t j = 0; j < count; ++j) {
                const std::uint32_t target = ctz::targetOrdinal(n, j);
                putU32(image.data() + 4u * j, physical[target]);
            }
        }
        std::memcpy(image.data() + headerLen, content[n].data(), cap);
        CHECK_EQ(device->erase(physical[n]), LSFS_OK);
        CHECK_EQ(device->program(physical[n], 0, image.data(), bs), LSFS_OK);
    }

    const std::uint64_t total = ctz::cumulativeDataBytes(nBlocks, bs);
    std::uint32_t maxSteps = 0;
    for (std::uint64_t off = 0; off < total; off += 7) {
        ctz::ByteLocate located;
        CHECK_EQ(ctz::locateByte(*device, physical[nBlocks - 1],
                                 nBlocks - 1, off, bs, located),
                 LSFS_OK);
        maxSteps = std::max(maxSteps, located.steps);
        const std::uint32_t ordinal = located.ordinal;
        const std::uint64_t regionStart =
            ctz::cumulativeDataBytes(ordinal, bs);
        const std::uint32_t inData =
            static_cast<std::uint32_t>(off - regionStart);
        CHECK_EQ(located.physical, physical[ordinal]);
        CHECK_EQ(located.physicalOffset,
                 ctz::headerBytes(ordinal) + inData);
        CHECK_EQ(device->blockData(located.physical)[located.physicalOffset],
                 content[ordinal][inData]);
    }

    // Exhaustive target-ordinal hop count check.
    std::uint32_t maxHops = 0;
    for (std::uint32_t target = 0; target < nBlocks; ++target) {
        ctz::LocateResult result;
        CHECK_EQ(ctz::locateOrdinal(*device, physical[nBlocks - 1],
                                    nBlocks - 1, target, result),
                 LSFS_OK);
        CHECK_EQ(result.physical, physical[target]);
        maxHops = std::max(maxHops, result.steps);
    }
    std::printf("    CTZ max hops for N=%u: %u\n", nBlocks, maxHops);
    // The CTZ descent is O(log N); the conservative bound is 2*log2(N)+4.
    CHECK(maxHops <= 2u * (ctz::ctz32(nBlocks) + 1u) + 4u);
}

TEST_CASE(rev_wrap_comparison) {
    CHECK(revNewer(2, 1));
    CHECK(!revNewer(1, 2));
    // Wrap-around: 0 is newer than 0xFFFFFFFE by modular difference.
    CHECK(revNewer(0u, 0xFFFFFFFEu));
    CHECK(!revNewer(0xFFFFFFFEu, 0u));
    CHECK(revNewer(0x80000000u, 0x7FFFFFFFu));
    CHECK(!revNewer(0x7FFFFFFFu, 0x80000000u));
    CHECK_EQ(revNext(0xFFFFFFFFu), 0u);
}

LSFS_TEST_MAIN()
