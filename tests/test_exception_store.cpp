#include "test_helpers.hpp"

#include <cstring>

using namespace dmsnap;
using namespace dmsnap_test;

namespace {

std::uint32_t readU32LE(const std::uint8_t* p) {
    return static_cast<std::uint32_t>(p[0]) |
           (static_cast<std::uint32_t>(p[1]) << 8) |
           (static_cast<std::uint32_t>(p[2]) << 16) |
           (static_cast<std::uint32_t>(p[3]) << 24);
}

std::uint64_t readU64LE(const std::uint8_t* p) {
    std::uint64_t value = 0;
    for (int i = 0; i < 8; ++i) {
        value |= static_cast<std::uint64_t>(p[i]) << (8 * i);
    }
    return value;
}

}  // namespace

TEST_CASE(header_layout_matches_persistent_spec) {
    constexpr std::uint32_t cs = 64;
    constexpr std::uint32_t m = 4;
    MemoryByteDevice cow(cowCapacityBytes(cs, m, 2));
    auto store = ExceptionStore::format(cow, cs, m);

    std::uint8_t header[32] = {};
    cow.readBytes(0, header, sizeof(header));
    CHECK(std::memcmp(header, "DM-SNAP1", 8) == 0);
    CHECK_EQ(readU32LE(header + 8), kFormatVersion);
    CHECK_EQ(readU32LE(header + 12), kHeaderValidFlag);
    CHECK_EQ(readU32LE(header + 16), cs);
    CHECK_EQ(readU32LE(header + 20), m);

    const HeaderInfo info = ExceptionStore::readHeader(cow);
    CHECK_EQ(info.chunk_size, cs);
    CHECK_EQ(info.m, m);
    CHECK((info.flags & kHeaderValidFlag) != 0);
    CHECK_EQ(store->chunkSize(), cs);
    CHECK_EQ(store->m(), m);
}

TEST_CASE(append_scan_sentinel_lookup_and_reopen) {
    constexpr std::uint32_t cs = 64;
    constexpr std::uint32_t m = 4;
    MemoryByteDevice cow(cowCapacityBytes(cs, m, 1));
    auto store = ExceptionStore::format(cow, cs, m);

    for (std::uint64_t old_chunk = 0; old_chunk < 4; ++old_chunk) {
        SlotLocation slot = store->allocateSlot();
        store->appendRecord(slot, old_chunk);
    }
    CHECK_EQ(store->entryCount(), static_cast<std::size_t>(4));

    for (std::uint64_t old_chunk = 0; old_chunk < 4; ++old_chunk) {
        ExceptionEntry entry;
        CHECK(store->lookup(old_chunk, entry));
        const SlotLocation expected_slot = store->locationOf(old_chunk);
        CHECK_EQ(entry.new_chunk, expected_slot.data_chunk);
        CHECK_EQ(entry.old_chunk, old_chunk);
        const ExceptionEntry raw = store->readRecord(expected_slot);
        CHECK_EQ(raw.old_chunk, old_chunk);
        CHECK_EQ(raw.new_chunk, expected_slot.data_chunk);
    }
    ExceptionEntry missing;
    CHECK(!store->lookup(99, missing));

    // Raw on-disk record for slot 1 of region 0 sits at byte 64 + 16.
    std::uint8_t raw[16] = {};
    cow.readBytes(64 + 16, raw, 16);
    CHECK_EQ(readU64LE(raw), 1u);
    CHECK_EQ(readU64LE(raw + 8),
             ExceptionStore::dataChunkIndex(m, 0, 1));

    // Reopen from the persistent image and rebuild the table.
    RecoveryReport report;
    auto reopened = ExceptionStore::open(cow, {}, &report);
    CHECK_EQ(report.valid_entries, static_cast<std::size_t>(4));
    CHECK_EQ(report.torn_slots_repaired, static_cast<std::size_t>(0));
    CHECK_EQ(reopened->entryCount(), static_cast<std::size_t>(4));
    for (std::uint64_t old_chunk = 0; old_chunk < 4; ++old_chunk) {
        ExceptionEntry entry;
        CHECK(reopened->lookup(old_chunk, entry));
        CHECK_EQ(entry.new_chunk,
                 ExceptionStore::dataChunkIndex(m, 0,
                                                 static_cast<std::uint32_t>(
                                                     old_chunk)));
    }
}

TEST_CASE(cross_multiple_metadata_regions_layout_and_order) {
    constexpr std::uint32_t cs = 64;
    constexpr std::uint32_t m = 4;
    constexpr std::size_t regions = 5;
    MemoryByteDevice cow(cowCapacityBytes(cs, m, regions));
    auto store = ExceptionStore::format(cow, cs, m);

    constexpr std::uint64_t total = 17;  // fills 4 regions + one slot in r4
    std::vector<SlotLocation> locations;
    for (std::uint64_t n = 0; n < total; ++n) {
        SlotLocation slot = store->allocateSlot();
        store->appendRecord(slot, n);
        locations.push_back(slot);
    }

    for (std::uint64_t n = 0; n < total; ++n) {
        const std::uint64_t region = n / m;
        const std::uint32_t slot = static_cast<std::uint32_t>(n % m);
        CHECK_EQ(locations[n].region, region);
        CHECK_EQ(locations[n].slot, slot);
        CHECK_EQ(locations[n].meta_chunk,
                 ExceptionStore::metaChunkIndex(m, region));
        CHECK_EQ(locations[n].data_chunk,
                 ExceptionStore::dataChunkIndex(m, region, slot));
        CHECK_EQ(locations[n].meta_offset,
                 ExceptionStore::recordOffset(cs, m, region, slot));
        const ExceptionEntry raw = store->readRecord(locations[n]);
        CHECK_EQ(raw.old_chunk, n);
        CHECK_EQ(raw.new_chunk, locations[n].data_chunk);
    }

    // The 17th record opens region 4 after crossing the M data chunks of r3.
    const SlotLocation last = locations.back();
    CHECK_EQ(last.region, 4u);
    CHECK_EQ(last.slot, 0u);
    CHECK_EQ(last.meta_chunk, 21u);   // 1 + 4*(4+1)
    CHECK_EQ(last.data_chunk, 22u);
    CHECK_EQ(last.meta_offset, static_cast<std::size_t>(21) * cs);
    CHECK_EQ(ExceptionStore::metaChunkIndex(m, 4),
             ExceptionStore::metaChunkIndex(m, 3) + 1 + m);

    const auto& order = store->orderedEntries();
    CHECK_EQ(order.size(), total);
    for (std::size_t i = 0; i < order.size(); ++i) {
        CHECK_EQ(order[i].entry.old_chunk, static_cast<std::uint64_t>(i));
    }

    auto reopened = ExceptionStore::open(cow);
    CHECK_EQ(reopened->entryCount(), total);
    for (std::uint64_t n = 0; n < total; ++n) {
        ExceptionEntry entry;
        CHECK(reopened->lookup(n, entry));
        CHECK_EQ(entry.new_chunk, locations[n].data_chunk);
    }

    // Fill the remaining three slots of region 4 (capacity is 5*M = 20).
    for (std::uint64_t n = total; n < static_cast<std::uint64_t>(regions) * m;
         ++n) {
        SlotLocation slot = store->allocateSlot();
        CHECK_EQ(slot.region, 4u);
        store->appendRecord(slot, n);
    }
    CHECK_EQ(store->entryCount(), static_cast<std::size_t>(regions) * m);

    // Every region and slot is now occupied: the next allocation must fail.
    CHECK_THROWS(store->allocateSlot());
}

TEST_CASE(store_capacity_exhaustion_throws) {
    constexpr std::uint32_t cs = 64;
    constexpr std::uint32_t m = 4;
    MemoryByteDevice cow(cowCapacityBytes(cs, m, 1));  // one region only
    auto store = ExceptionStore::format(cow, cs, m);
    for (std::uint64_t n = 0; n < m; ++n) {
        SlotLocation slot = store->allocateSlot();
        store->appendRecord(slot, n);
    }
    CHECK_THROWS(store->allocateSlot());
    CHECK_THROWS(store->appendRecord(store->allocateSlot(), 99));
}

TEST_CASE(invalid_header_is_rejected) {
    MemoryByteDevice garbage(1024);
    std::uint8_t junk[16] = {0xDE, 0xAD, 0xBE, 0xEF};
    garbage.writeBytes(0, junk, sizeof(junk));
    CHECK_THROWS(ExceptionStore::open(garbage));

    MemoryByteDevice cow(cowCapacityBytes(64, 4, 1));
    auto store = ExceptionStore::format(cow, 64, 4);
    // Corrupt magic.
    std::uint8_t bad_magic[8] = {'X', 'X', 'X', 'X', 'X', 'X', 'X', 'X'};
    cow.writeBytes(0, bad_magic, 8);
    CHECK_THROWS(ExceptionStore::open(cow));

    // Clear the valid flag.
    std::uint8_t zero_flags[4] = {0, 0, 0, 0};
    cow.writeBytes(12, zero_flags, 4);
    CHECK_THROWS(ExceptionStore::open(cow));
}

TEST_CASE(torn_tail_record_is_repaired_on_open) {
    constexpr std::uint32_t cs = 64;
    constexpr std::uint32_t m = 4;
    MemoryByteDevice cow(cowCapacityBytes(cs, m, 1));
    auto store = ExceptionStore::format(cow, cs, m);
    for (std::uint64_t old_chunk = 0; old_chunk < 2; ++old_chunk) {
        SlotLocation slot = store->allocateSlot();
        store->appendRecord(slot, old_chunk);
    }

    // A torn/garbage record at slot 2: (old=5, new=0) does not match the
    // positional data chunk (4), so recovery must discard and repair it.
    std::uint8_t torn[16] = {};
    torn[0] = 5;
    cow.writeBytes(64 + 2 * 16, torn, 16);

    RecoveryReport report;
    auto recovered = ExceptionStore::open(cow, {}, &report);
    CHECK_EQ(report.valid_entries, static_cast<std::size_t>(2));
    CHECK_EQ(report.torn_slots_repaired, static_cast<std::size_t>(1));
    CHECK_EQ(recovered->entryCount(), static_cast<std::size_t>(2));

    // The repaired slot is reusable and the engine keeps working.
    SlotLocation next = recovered->allocateSlot();
    CHECK_EQ(next.slot, 2u);
    recovered->appendRecord(next, 5);
    ExceptionEntry entry;
    CHECK(recovered->lookup(5, entry));
    CHECK_EQ(entry.new_chunk, ExceptionStore::dataChunkIndex(m, 0, 2));
}

TEST_CASE(reverse_zeroing_keeps_unmerged_prefix_recoverable) {
    constexpr std::uint32_t cs = 64;
    constexpr std::uint32_t m = 4;
    MemoryByteDevice cow(cowCapacityBytes(cs, m, 2));
    auto store = ExceptionStore::format(cow, cs, m);
    for (std::uint64_t n = 0; n < 6; ++n) {
        SlotLocation slot = store->allocateSlot();
        store->appendRecord(slot, n);
    }

    auto reopen_count = [&]() {
        auto reopened = ExceptionStore::open(cow);
        return reopened->entryCount();
    };

    // Reverse merge order: zero old 5 (r1j1), then old 4 (r1j0).
    store->zeroRecord(store->locationOf(5));
    store->zeroRecord(store->locationOf(4));
    CHECK_EQ(reopen_count(), static_cast<std::size_t>(4));
    {
        auto reopened = ExceptionStore::open(cow);
        for (std::uint64_t n = 0; n < 4; ++n) {
            CHECK(reopened->hasException(n));
        }
        CHECK(!reopened->hasException(4));
        CHECK(!reopened->hasException(5));
    }

    // Continue reverse: zero old 3 (last slot of region 0). The remaining
    // live records are a contiguous prefix of region 0.
    store->zeroRecord(store->locationOf(3));
    CHECK_EQ(reopen_count(), static_cast<std::size_t>(3));
    {
        auto reopened = ExceptionStore::open(cow);
        CHECK(reopened->hasException(0));
        CHECK(reopened->hasException(1));
        CHECK(reopened->hasException(2));
        CHECK(!reopened->hasException(3));
    }

    // Forward (non-reverse) zeroing would hit the sentinel rule and hide the
    // later records; the merge protocol deliberately uses reverse order.
    store->zeroRecord(store->locationOf(0));  // zero first slot while 1,2 live
    auto reopened = ExceptionStore::open(cow);
    CHECK_EQ(reopened->entryCount(), static_cast<std::size_t>(0));
}
