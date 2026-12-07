#include "test_helpers.hpp"

#include <algorithm>
#include <cstring>

using namespace dmsnap;
using namespace dmsnap_test;

namespace {

std::vector<std::uint8_t> buildSeedImage(std::uint64_t chunk_count,
                                         std::uint32_t chunk_size) {
    std::vector<std::uint8_t> image(static_cast<std::size_t>(chunk_count) *
                                    chunk_size);
    std::vector<std::uint8_t> block(chunk_size);
    for (std::uint64_t chunk = 0; chunk < chunk_count; ++chunk) {
        fillSeed(block.data(), chunk_size, chunk);
        std::memcpy(image.data() +
                        static_cast<std::size_t>(chunk) * chunk_size,
                    block.data(), chunk_size);
    }
    return image;
}

bool allMetadataSlotsZero(ByteDevice& cow, std::uint32_t cs,
                          std::uint32_t m, std::size_t regions) {
    const std::size_t record_bytes = m * kEntrySize;
    std::vector<std::uint8_t> region(
        ExceptionStore::metaChunkIndex(m, 0) * 0 + cs);  // one chunk
    for (std::size_t k = 0; k < regions; ++k) {
        const std::size_t offset =
            static_cast<std::size_t>(ExceptionStore::metaChunkIndex(
                m, static_cast<std::uint64_t>(k))) *
            cs;
        cow.readBytes(offset, region.data(), cs);
        for (std::size_t i = 0; i < record_bytes; ++i) {
            if (region[i] != 0) {
                return false;
            }
        }
    }
    return true;
}

}  // namespace

TEST_CASE(merge_writes_back_in_reverse_order_and_zeroes_records) {
    constexpr std::uint32_t cs = 64;
    constexpr std::uint32_t m = 4;
    constexpr std::uint64_t origin_chunks = 12;
    constexpr std::uint64_t written = 10;  // crosses 3 metadata regions

    auto origin_mem = makeSeededOrigin(origin_chunks, cs);
    LoggingDevice origin_log(*origin_mem);
    OriginVolume origin(origin_log, cs);

    MemoryByteDevice cow_mem(cowCapacityBytes(cs, m, 3));
    LoggingDevice cow_log(cow_mem);
    auto snapshot = Snapshot::create(cow_log, origin, m);

    std::vector<std::uint8_t> payload(cs);
    for (std::uint64_t chunk = 0; chunk < written; ++chunk) {
        fillWrite(payload.data(), cs, chunk);
        snapshot->writeOriginChunk(chunk, payload.data());
    }
    CHECK_EQ(snapshot->exceptionCount(), written);

    // Expected merge order: reverse append order.
    const std::vector<LiveEntry> plan = snapshot->store().orderedEntries();
    std::vector<std::size_t> expected_zero_offsets;
    std::vector<std::size_t> expected_origin_offsets;
    for (auto it = plan.rbegin(); it != plan.rend(); ++it) {
        expected_zero_offsets.push_back(it->slot.meta_offset);
        expected_origin_offsets.push_back(
            static_cast<std::size_t>(it->entry.old_chunk) * cs);
    }

    cow_log.writes.clear();
    origin_log.writes.clear();

    const std::size_t merged = snapshot->merge();
    CHECK_EQ(merged, static_cast<std::size_t>(written));

    // COW side: exactly the 16-byte zero records, in reverse slot order.
    std::vector<std::size_t> actual_zero_offsets;
    for (const auto& write : cow_log.writes) {
        CHECK_EQ(write.length, kEntrySize);
        actual_zero_offsets.push_back(write.offset);
    }
    CHECK_EQ(actual_zero_offsets.size(), expected_zero_offsets.size());
    for (std::size_t i = 0; i < expected_zero_offsets.size(); ++i) {
        CHECK_MSG(actual_zero_offsets[i] == expected_zero_offsets[i],
                  "zero write order mismatch at index " + std::to_string(i));
    }

    // Origin side: one full-chunk writeback per exception, reverse chunk order.
    CHECK_EQ(origin_log.writes.size(), expected_origin_offsets.size());
    for (std::size_t i = 0; i < expected_origin_offsets.size(); ++i) {
        CHECK_EQ(origin_log.writes[i].length, static_cast<std::size_t>(cs));
        CHECK_EQ(origin_log.writes[i].offset, expected_origin_offsets[i]);
    }

    // After merge the origin is byte-identical to the original seed image.
    const std::vector<std::uint8_t> seed_image =
        buildSeedImage(origin_chunks, cs);
    CHECK(bytesEqual(origin_mem->data(), seed_image.data(),
                     seed_image.size()));

    CHECK_EQ(snapshot->exceptionCount(), static_cast<std::size_t>(0));
    CHECK(allMetadataSlotsZero(cow_mem, cs, m, 3));

    auto reopened = ExceptionStore::open(cow_log);
    CHECK_EQ(reopened->entryCount(), static_cast<std::size_t>(0));

    // Merge is idempotent: a second merge does nothing and keeps the image.
    CHECK_EQ(snapshot->merge(), static_cast<std::size_t>(0));
    CHECK(bytesEqual(origin_mem->data(), seed_image.data(),
                     seed_image.size()));

    // Snapshot reads now fall back to the restored origin.
    std::vector<std::uint8_t> viewed(cs);
    CHECK(!snapshot->readChunk(3, viewed.data()));
    std::vector<std::uint8_t> expected(cs);
    fillSeed(expected.data(), cs, 3);
    CHECK(bytesEqual(viewed.data(), expected.data(), cs));
}

TEST_CASE(full_merge_byte_for_byte_consistency_and_store_reuse) {
    constexpr std::uint32_t cs = 256;
    constexpr std::uint32_t m = 8;
    constexpr std::uint64_t origin_chunks = 32;
    constexpr std::uint64_t written = 20;  // 8 + 8 + 4 across 3 regions

    auto origin_device = makeSeededOrigin(origin_chunks, cs);
    OriginVolume origin(*origin_device, cs);
    MemoryByteDevice cow(cowCapacityBytes(cs, m, 3));
    auto snapshot = Snapshot::create(cow, origin, m);

    std::vector<std::uint8_t> payload(cs);
    for (std::uint64_t chunk = 0; chunk < written; ++chunk) {
        fillWrite(payload.data(), cs, chunk);
        snapshot->writeOriginChunk(chunk, payload.data());
    }

    CHECK_EQ(snapshot->merge(), static_cast<std::size_t>(written));

    const std::vector<std::uint8_t> seed_image =
        buildSeedImage(origin_chunks, cs);
    CHECK_MSG(bytesEqual(origin_device->data(), seed_image.data(),
                         seed_image.size()),
              "origin must be byte-for-byte identical to the seed after merge");

    CHECK_EQ(snapshot->exceptionCount(), static_cast<std::size_t>(0));

    // The recycled store can serve new writes after a completed merge: the
    // first free canonical slot is region 0 slot 0, whose data chunk is
    // overwritten with the current (restored seed) origin block.
    std::vector<std::uint8_t> fresh(cs, 0x77);
    snapshot->writeOriginChunk(0, fresh.data());
    CHECK_EQ(snapshot->exceptionCount(), static_cast<std::size_t>(1));

    std::vector<std::uint8_t> viewed(cs);
    CHECK(snapshot->readChunk(0, viewed.data()));
    std::vector<std::uint8_t> expected_seed(cs);
    fillSeed(expected_seed.data(), cs, 0);
    CHECK(bytesEqual(viewed.data(), expected_seed.data(), cs));

    std::vector<std::uint8_t> origin_block(cs);
    origin.readChunk(0, origin_block.data());
    CHECK_EQ(origin_block[0], static_cast<std::uint8_t>(0x77));
    CHECK_EQ(origin_block[cs - 1], static_cast<std::uint8_t>(0x77));
}

TEST_CASE(merge_on_untouched_snapshot_is_noop) {
    constexpr std::uint32_t cs = 64;
    auto origin_device = makeSeededOrigin(4, cs);
    OriginVolume origin(*origin_device, cs);
    MemoryByteDevice cow(cowCapacityBytes(cs, 4, 1));
    auto snapshot = Snapshot::create(cow, origin, 4);
    CHECK_EQ(snapshot->merge(), static_cast<std::size_t>(0));
    CHECK_EQ(snapshot->exceptionCount(), static_cast<std::size_t>(0));
    const std::vector<std::uint8_t> seed = buildSeedImage(4, cs);
    CHECK(bytesEqual(origin_device->data(), seed.data(), seed.size()));
}
