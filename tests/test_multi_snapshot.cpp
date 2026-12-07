#include "test_helpers.hpp"

#include <algorithm>
#include <atomic>
#include <thread>

using namespace dmsnap;
using namespace dmsnap_test;

namespace {

void fillConstant(std::uint8_t* buffer, std::uint32_t chunk_size,
                   std::uint8_t value) {
    std::fill(buffer, buffer + chunk_size, value);
}

}  // namespace

TEST_CASE(independent_snapshots_have_independent_exception_tables) {
    constexpr std::uint32_t cs = 64;
    constexpr std::uint32_t m = 4;
    constexpr std::uint64_t origin_chunks = 16;

    auto origin_device = makeSeededOrigin(origin_chunks, cs);
    OriginVolume origin(*origin_device, cs);
    SnapshotFleet fleet(origin);

    MemoryByteDevice cow_a(cowCapacityBytes(cs, m, 2));
    MemoryByteDevice cow_b(cowCapacityBytes(cs, m, 2));
    Snapshot& snap_a = fleet.addSnapshot(cow_a, m);

    std::vector<std::uint8_t> buffer(cs);
    // Phase 1: only snapshot A exists; overwrite chunks 0..3 with 0xA1.
    fillConstant(buffer.data(), cs, 0xA1);
    for (std::uint64_t chunk = 0; chunk < 4; ++chunk) {
        fleet.writeOriginChunk(chunk, buffer.data());
    }

    // Snapshot B is mounted later, after A's writes.
    Snapshot& snap_b = fleet.addSnapshot(cow_b, m);

    // Phase 2: overwrite chunks 0..7 with 0xB2 while both snapshots mounted.
    fillConstant(buffer.data(), cs, 0xB2);
    for (std::uint64_t chunk = 0; chunk < 8; ++chunk) {
        fleet.writeOriginChunk(chunk, buffer.data());
    }

    // Origin final state.
    std::vector<std::uint8_t> origin_block(cs);
    for (std::uint64_t chunk = 0; chunk < 8; ++chunk) {
        origin.readChunk(chunk, origin_block.data());
        CHECK_EQ(origin_block[0], static_cast<std::uint8_t>(0xB2));
    }
    for (std::uint64_t chunk = 8; chunk < origin_chunks; ++chunk) {
        CHECK(chunkMatches(*origin_device, chunk, cs, false));
    }

    CHECK_EQ(snap_a.exceptionCount(), static_cast<std::size_t>(8));
    CHECK_EQ(snap_b.exceptionCount(), static_cast<std::size_t>(8));

    std::vector<std::uint8_t> viewed(cs);
    std::vector<std::uint8_t> expected(cs);

    // A captured the seed before phase 1 for chunks 0..3 and before phase 2
    // for chunks 4..7: A serves the original seed for every protected chunk.
    for (std::uint64_t chunk = 0; chunk < 8; ++chunk) {
        CHECK(snap_a.readChunk(chunk, viewed.data()));
        fillSeed(expected.data(), cs, chunk);
        CHECK_MSG(bytesEqual(viewed.data(), expected.data(), cs),
                  "snapshot A chunk " + std::to_string(chunk));
    }
    CHECK(!snap_a.readChunk(8, viewed.data()));  // untouched -> origin seed
    fillSeed(expected.data(), cs, 8);
    CHECK(bytesEqual(viewed.data(), expected.data(), cs));

    // B mounted after A's phase-1 writes: chunks 0..3 were already 0xA1 when
    // B's COW copied them; chunks 4..7 still held the seed.
    for (std::uint64_t chunk = 0; chunk < 4; ++chunk) {
        CHECK(snap_b.readChunk(chunk, viewed.data()));
        fillConstant(expected.data(), cs, 0xA1);
        CHECK_MSG(bytesEqual(viewed.data(), expected.data(), cs),
                  "snapshot B early chunk " + std::to_string(chunk) +
                      " must capture the 0xA1 image");
    }
    for (std::uint64_t chunk = 4; chunk < 8; ++chunk) {
        CHECK(snap_b.readChunk(chunk, viewed.data()));
        fillSeed(expected.data(), cs, chunk);
        CHECK_MSG(bytesEqual(viewed.data(), expected.data(), cs),
                  "snapshot B seed chunk " + std::to_string(chunk));
    }
    CHECK(!snap_b.readChunk(8, viewed.data()));
    fillSeed(expected.data(), cs, 8);
    CHECK(bytesEqual(viewed.data(), expected.data(), cs));

    // The two COW volumes are independent byte images.
    CHECK(cow_a.data() != cow_b.data());
}

TEST_CASE(concurrent_writes_with_multiple_snapshots_are_coherent) {
    constexpr std::uint32_t cs = 256;
    constexpr std::uint32_t m = 8;
    constexpr std::uint64_t origin_chunks = 64;

    auto origin_device = makeSeededOrigin(origin_chunks, cs);
    OriginVolume origin(*origin_device, cs);
    SnapshotFleet fleet(origin);

    std::vector<std::unique_ptr<MemoryByteDevice>> cows;
    for (int snapshot = 0; snapshot < 3; ++snapshot) {
        cows.push_back(
            std::make_unique<MemoryByteDevice>(cowCapacityBytes(cs, m, 8)));
        fleet.addSnapshot(*cows.back(), m);
    }

    // Phase 1: four threads own disjoint chunk ranges (exact origin checks).
    std::atomic<bool> start{false};
    std::vector<std::thread> workers;
    for (int thread = 0; thread < 4; ++thread) {
        workers.emplace_back([&, thread]() {
            while (!start.load(std::memory_order_acquire)) {
                std::this_thread::yield();
            }
            std::vector<std::uint8_t> buffer(cs);
            for (int i = 0; i < 16; ++i) {
                const std::uint64_t chunk =
                    static_cast<std::uint64_t>(thread * 16 + i);
                fillWrite(buffer.data(), cs, chunk);
                fleet.writeOriginChunk(chunk, buffer.data());
            }
        });
    }
    start.store(true, std::memory_order_release);
    for (auto& worker : workers) {
        worker.join();
    }

    for (std::uint64_t chunk = 0; chunk < origin_chunks; ++chunk) {
        CHECK(chunkMatches(*origin_device, chunk, cs, true));
    }

    std::vector<std::uint8_t> viewed(cs);
    std::vector<std::uint8_t> expected(cs);
    for (Snapshot* snapshot : fleet.snapshots()) {
        CHECK_EQ(snapshot->exceptionCount(), origin_chunks);
        for (std::uint64_t chunk = 0; chunk < origin_chunks; ++chunk) {
            CHECK(snapshot->readChunk(chunk, viewed.data()));
            fillSeed(expected.data(), cs, chunk);
            CHECK_MSG(bytesEqual(viewed.data(), expected.data(), cs),
                      "concurrent snapshot view chunk " + std::to_string(chunk));
        }
    }

    // Phase 2: overlapping hot chunks from six threads with repeated writes.
    // The first write to each chunk under the fleet lock preserves the seed in
    // every snapshot; later writes only update the origin.
    auto hot_origin = makeSeededOrigin(32, cs);
    OriginVolume hot_origin_volume(*hot_origin, cs);
    SnapshotFleet hot_fleet(hot_origin_volume);
    std::vector<std::unique_ptr<MemoryByteDevice>> hot_cows;
    for (int snapshot = 0; snapshot < 3; ++snapshot) {
        hot_cows.push_back(
            std::make_unique<MemoryByteDevice>(cowCapacityBytes(cs, m, 4)));
        hot_fleet.addSnapshot(*hot_cows.back(), m);
    }

    std::atomic<bool> hot_start{false};
    std::vector<std::thread> hot_workers;
    for (int thread = 0; thread < 6; ++thread) {
        hot_workers.emplace_back([&, thread]() {
            while (!hot_start.load(std::memory_order_acquire)) {
                std::this_thread::yield();
            }
            std::vector<std::uint8_t> buffer(cs);
            for (int round = 0; round < 4; ++round) {
                fillConstant(buffer.data(), cs,
                              static_cast<std::uint8_t>(0x30 + thread));
                for (std::uint64_t chunk = 0; chunk < 32; ++chunk) {
                    // Different traversal order per thread/round.
                    const std::uint64_t ordered =
                        (chunk + static_cast<std::uint64_t>(thread) * round) %
                        32;
                    hot_fleet.writeOriginChunk(ordered, buffer.data());
                }
            }
        });
    }
    hot_start.store(true, std::memory_order_release);
    for (auto& worker : hot_workers) {
        worker.join();
    }

    for (Snapshot* snapshot : hot_fleet.snapshots()) {
        CHECK_EQ(snapshot->exceptionCount(), static_cast<std::size_t>(32));
        for (std::uint64_t chunk = 0; chunk < 32; ++chunk) {
            CHECK(snapshot->readChunk(chunk, viewed.data()));
            fillSeed(expected.data(), cs, chunk);
            CHECK_MSG(bytesEqual(viewed.data(), expected.data(), cs),
                      "hot concurrent snapshot chunk " +
                          std::to_string(chunk));
        }
    }
}
