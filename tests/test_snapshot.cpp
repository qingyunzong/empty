#include "test_helpers.hpp"

using namespace dmsnap;
using namespace dmsnap_test;

TEST_CASE(snapshot_read_redirects_to_cow_and_falls_back_to_origin) {
    constexpr std::uint32_t cs = 256;
    constexpr std::uint32_t m = 8;
    constexpr std::uint64_t origin_chunks = 8;

    auto origin_device = makeSeededOrigin(origin_chunks, cs);
    OriginVolume origin(*origin_device, cs);
    MemoryByteDevice cow(cowCapacityBytes(cs, m, 2));
    auto snapshot = Snapshot::create(cow, origin, m);

    std::vector<std::uint8_t> seed_block(cs);
    fillSeed(seed_block.data(), cs, 0);

    std::vector<std::uint8_t> read_back(cs);
    CHECK(!snapshot->readChunk(0, read_back.data()));  // miss -> origin
    CHECK(bytesEqual(read_back.data(), seed_block.data(), cs));

    std::vector<std::uint8_t> new_block(cs);
    fillWrite(new_block.data(), cs, 0);
    snapshot->writeOriginChunk(0, new_block.data());

    CHECK(snapshot->readChunk(0, read_back.data()));  // hit -> COW
    CHECK(bytesEqual(read_back.data(), seed_block.data(), cs));
    CHECK(chunkMatches(*origin_device, 0, cs, /*write_pattern=*/true));

    // Untouched chunk still falls back to the origin.
    CHECK(!snapshot->readChunk(1, read_back.data()));
    CHECK(chunkMatches(*origin_device, 1, cs, /*write_pattern=*/false));
    CHECK_EQ(snapshot->exceptionCount(), static_cast<std::size_t>(1));
}

TEST_CASE(repeated_origin_writes_coe_single_exception) {
    constexpr std::uint32_t cs = 128;
    constexpr std::uint32_t m = 8;
    auto origin_device = makeSeededOrigin(4, cs);
    OriginVolume origin(*origin_device, cs);
    MemoryByteDevice cow(cowCapacityBytes(cs, m, 1));
    auto snapshot = Snapshot::create(cow, origin, m);

    std::vector<std::uint8_t> payload(cs);
    for (int round = 0; round < 5; ++round) {
        std::fill(payload.begin(), payload.end(),
                  static_cast<std::uint8_t>(0x10 + round));
        snapshot->writeOriginChunk(2, payload.data());
    }

    // Only the first overwrite triggered a COW copy.
    CHECK_EQ(snapshot->exceptionCount(), static_cast<std::size_t>(1));
    ExceptionEntry entry;
    CHECK(snapshot->store().lookup(2, entry));

    // The snapshot still serves the original pre-write block.
    std::vector<std::uint8_t> expected_seed(cs);
    fillSeed(expected_seed.data(), cs, 2);
    std::vector<std::uint8_t> viewed(cs);
    CHECK(snapshot->readChunk(2, viewed.data()));
    CHECK(bytesEqual(viewed.data(), expected_seed.data(), cs));

    // The origin holds the last write.
    std::vector<std::uint8_t> origin_block(cs);
    origin.readChunk(2, origin_block.data());
    CHECK_EQ(origin_block[0], static_cast<std::uint8_t>(0x14));
    CHECK_EQ(origin_block[cs - 1], static_cast<std::uint8_t>(0x14));
}

TEST_CASE(snapshot_view_survives_engine_reopen) {
    constexpr std::uint32_t cs = 64;
    constexpr std::uint32_t m = 4;
    auto origin_device = makeSeededOrigin(12, cs);
    OriginVolume origin(*origin_device, cs);
    MemoryByteDevice cow(cowCapacityBytes(cs, m, 3));

    {
        auto snapshot = Snapshot::create(cow, origin, m);
        std::vector<std::uint8_t> payload(cs);
        for (std::uint64_t chunk = 0; chunk < 10; ++chunk) {
            fillWrite(payload.data(), cs, chunk);
            snapshot->writeOriginChunk(chunk, payload.data());
        }
        CHECK_EQ(snapshot->exceptionCount(), static_cast<std::size_t>(10));
    }

    RecoveryReport report;
    auto reopened = Snapshot::reopen(cow, origin, &report);
    CHECK_EQ(report.valid_entries, static_cast<std::size_t>(10));
    CHECK_EQ(reopened->exceptionCount(), static_cast<std::size_t>(10));

    std::vector<std::uint8_t> viewed(cs);
    for (std::uint64_t chunk = 0; chunk < 10; ++chunk) {
        CHECK(reopened->readChunk(chunk, viewed.data()));
        std::vector<std::uint8_t> expected(cs);
        fillSeed(expected.data(), cs, chunk);
        CHECK_MSG(bytesEqual(viewed.data(), expected.data(), cs),
                  "reopened snapshot chunk " + std::to_string(chunk) +
                      " must serve the preserved seed");
    }
    // Chunk 10 was never written: origin fallback still works.
    CHECK(!reopened->readChunk(10, viewed.data()));
    std::vector<std::uint8_t> expected(cs);
    fillSeed(expected.data(), cs, 10);
    CHECK(bytesEqual(viewed.data(), expected.data(), cs));
}

TEST_CASE(snapshot_create_validates_geometry) {
    MemoryByteDevice origin_device(4096);
    OriginVolume origin(origin_device, 64);
    MemoryByteDevice cow(4096);
    // M=8 needs 128 bytes per metadata chunk but chunk_size is only 64.
    CHECK_THROWS(Snapshot::create(cow, origin, 8));
    CHECK_THROWS(Snapshot::create(cow, origin, 0));
}
