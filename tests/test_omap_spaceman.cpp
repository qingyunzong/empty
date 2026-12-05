#include "cowfs/omap_spaceman.hpp"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <limits>
#include <string>
#include <vector>

namespace {

int failures = 0;

template <typename Left, typename Right>
void check_equal(const Left& left, const Right& right, const char* expression,
                 int line) {
    if (!(left == right)) {
        std::cerr << "FAIL line " << line << ": " << expression << '\n';
        ++failures;
    }
}

void check_true(bool value, const char* expression, int line) {
    if (!value) {
        std::cerr << "FAIL line " << line << ": " << expression << '\n';
        ++failures;
    }
}

#define CHECK(expression) check_true((expression), #expression, __LINE__)
#define CHECK_EQ(left, right) \
    check_equal((left), (right), #left " == " #right, __LINE__)

using cowfs::AllocationAvailability;
using cowfs::CowContainer;
using cowfs::FreeQueueEntry;
using cowfs::OmapIndex;
using cowfs::OmapVersion;
using cowfs::PhysicalRange;
using cowfs::Spaceman;
using cowfs::Status;
using cowfs::VolumeConfig;
using cowfs::VolumeStats;
using cowfs::Xid;

void test_omap_upper_bound_and_tombstone() {
    OmapIndex omap;
    CHECK_EQ(omap.add_version(7, 1, 100, 2), Status::ok);
    CHECK_EQ(omap.add_version(7, 3, 200, 4), Status::ok);
    CHECK_EQ(omap.add_tombstone(7, 5), Status::ok);
    CHECK_EQ(omap.add_version(8, 3, 300, 1), Status::ok);
    CHECK_EQ(omap.add_version(7, 3, 999, 1), Status::duplicate_key);
    CHECK_EQ(omap.add_snapshot(1), Status::ok);
    CHECK_EQ(omap.add_snapshot(3), Status::ok);
    CHECK_EQ(omap.add_snapshot(3), Status::duplicate_snapshot);

    CHECK(!omap.lookup(7, 0).has_value());
    CHECK_EQ(omap.lookup(7, 1)->paddr, 100U);
    CHECK_EQ(omap.lookup(7, 2)->paddr, 100U);
    CHECK_EQ(omap.lookup(7, 3)->paddr, 200U);
    CHECK_EQ(omap.lookup(7, 4)->paddr, 200U);
    CHECK(!omap.lookup(7, 5).has_value());
    CHECK(!omap.lookup(99, 5).has_value());

    const auto unreachable = omap.unreachable_versions(5);
    CHECK_EQ(unreachable.size(), static_cast<std::size_t>(0));

    CHECK_EQ(omap.remove_snapshot(3), Status::ok);
    const auto after_delete = omap.unreachable_versions(5);
    CHECK_EQ(after_delete.size(), static_cast<std::size_t>(1));
    CHECK_EQ(after_delete.front().key.xid, static_cast<Xid>(3));
    CHECK_EQ(after_delete.front().physical.paddr, 200U);
    CHECK_EQ(omap.mark_reclaimed(7, 3), Status::ok);
    CHECK(!omap.lookup(7, 3).has_value());
    CHECK_EQ(omap.lookup(7, 2)->paddr, 100U);
    CHECK_EQ(omap.mark_reclaimed(7, 3), Status::duplicate_key);

    const auto history = omap.history(7);
    CHECK_EQ(history.size(), static_cast<std::size_t>(3));
    CHECK(history.back().tombstone);

    OmapIndex extreme;
    const Xid maximum_xid = std::numeric_limits<Xid>::max();
    CHECK_EQ(extreme.add_version(1, maximum_xid - 1U, 1, 1), Status::ok);
    CHECK_EQ(extreme.add_version(1, maximum_xid, 2, 1), Status::ok);
    CHECK_EQ(extreme.lookup(1, maximum_xid)->paddr, 2U);
    CHECK_EQ(extreme.lookup(1, maximum_xid - 1U)->paddr, 1U);
}

void test_spaceman_generational_queue() {
    Spaceman spaceman(8);
    PhysicalRange first;
    PhysicalRange second;
    CHECK_EQ(spaceman.allocate(3, first), Status::ok);
    CHECK_EQ(spaceman.allocate(4, second), Status::ok);
    CHECK_EQ(first.paddr, 0U);
    CHECK_EQ(second.paddr, 3U);
    CHECK_EQ(spaceman.free_blocks(), 1U);

    CHECK_EQ(spaceman.release(2, first), Status::ok);
    CHECK_EQ(spaceman.pending_blocks(), 3U);
    CHECK_EQ(spaceman.free_blocks(), 1U);
    PhysicalRange probe;
    CHECK_EQ(spaceman.allocate(3, probe), Status::no_space);
    CHECK_EQ(spaceman.advance_live_xid(2), Status::ok);
    CHECK_EQ(spaceman.pending_blocks(), 3U);
    CHECK_EQ(spaceman.advance_live_xid(3), Status::ok);
    CHECK_EQ(spaceman.pending_blocks(), 0U);
    CHECK_EQ(spaceman.free_blocks(), 4U);
    CHECK_EQ(spaceman.advance_live_xid(2), Status::invalid_watermark);

    CHECK_EQ(spaceman.release(3, first), Status::range_not_allocated);
    CHECK_EQ(spaceman.release(3, first), Status::range_not_allocated);
    PhysicalRange overflowing;
    overflowing.paddr = std::numeric_limits<std::uint64_t>::max() - 1U;
    overflowing.blocks = 2;
    CHECK_EQ(spaceman.release(4, overflowing), Status::invalid_argument);
    std::string reason;
    CHECK(spaceman.check_invariants(&reason));

    const std::string checkpoint = spaceman.checkpoint();
    Status restored_status = Status::internal_error;
    auto restored = Spaceman::restore(checkpoint, &restored_status);
    CHECK(restored.has_value());
    CHECK_EQ(restored_status, Status::ok);
    CHECK_EQ(restored->free_blocks(), spaceman.free_blocks());
    CHECK_EQ(restored->pending_blocks(), spaceman.pending_blocks());
    CHECK_EQ(restored->min_live_xid(), spaceman.min_live_xid());
    CHECK(restored->check_invariants(&reason));
}

void test_quota_reserve_and_borrowing() {
    CowContainer container(8, 1);
    CHECK_EQ(container.add_volume("a", 2, 6), Status::ok);
    CHECK_EQ(container.add_volume("b", 4, 6), Status::ok);

    PhysicalRange range;
    CHECK_EQ(container.write_object("a", 1, 1, 4, &range), Status::ok);
    CHECK_EQ(range.paddr, 0U);
    CHECK_EQ(container.write_object("b", 1, 1, 4, &range), Status::ok);
    CHECK_EQ(container.write_object("a", 2, 2, 1, &range),
             Status::reserve_borrow_denied);
    CHECK_EQ(container.write_object("b", 2, 2, 1, &range),
             Status::reserve_borrow_denied);

    CowContainer quotas(16, 1);
    CHECK_EQ(quotas.add_volume("a", 4, 8), Status::ok);
    CHECK_EQ(quotas.add_volume("b", 4, 8), Status::ok);
    CHECK_EQ(quotas.write_object("a", 1, 1, 8, &range), Status::ok);
    const auto a = quotas.volume_stats("a");
    CHECK(a.has_value());
    CHECK_EQ(a->used_blocks, 8U);
    CHECK_EQ(a->quota_blocks, 8U);
    CHECK(!quotas.availability("a", 1).allowed);
    CHECK_EQ(quotas.write_object("a", 2, 2, 1, &range),
             Status::quota_exceeded);
    CHECK_EQ(quotas.write_object("b", 1, 1, 4, &range), Status::ok);

    CHECK_EQ(quotas.add_volume("bad", 5, 4),
             Status::reserve_exceeds_quota);
    CHECK_EQ(quotas.add_volume("over", 10, 16), Status::reserve_overcommit);
    CHECK_EQ(quotas.write_object("missing", 1, 1, 1, &range),
             Status::volume_not_found);

    CowContainer bytes(4, 4096);
    CHECK_EQ(bytes.add_volume_bytes("v", 8192, 8192), Status::ok);
    CHECK_EQ(bytes.add_volume_bytes("w", 1, 4096), Status::ok);
    CHECK_EQ(bytes.add_volume_bytes("x", 1, 1),
             Status::reserve_exceeds_quota);
    CHECK(bytes.verify_space_conservation());
}

void test_snapshot_interval_reclamation() {
    CowContainer container(32, 1);
    CHECK_EQ(container.add_volume("v", 0, 32), Status::ok);

    PhysicalRange p1;
    PhysicalRange p2;
    PhysicalRange p3;
    PhysicalRange p4;
    CHECK_EQ(container.write_object("v", 42, 1, 1, &p1), Status::ok);
    CHECK_EQ(container.create_snapshot("v", 1), Status::ok);
    CHECK_EQ(container.write_object("v", 42, 2, 1, &p2), Status::ok);
    CHECK_EQ(container.create_snapshot("v", 2), Status::ok);
    CHECK_EQ(container.write_object("v", 42, 3, 1, &p3), Status::ok);
    CHECK_EQ(container.write_object("v", 42, 4, 1, &p4), Status::ok);
    CHECK_EQ(container.create_snapshot("v", 4), Status::ok);

    CHECK_EQ(container.lookup("v", 42, 1)->paddr, p1.paddr);
    CHECK_EQ(container.lookup("v", 42, 2)->paddr, p2.paddr);
    CHECK_EQ(container.lookup("v", 42, 4)->paddr, p4.paddr);
    CHECK_EQ(container.lookup("v", 42, 4)->blocks, p4.blocks);
    CHECK_EQ(container.stats().live_blocks, 3U);
    const auto pending_after_write = container.pending_queue();
    CHECK_EQ(pending_after_write.size(), static_cast<std::size_t>(1));
    CHECK_EQ(pending_after_write.front().xid, static_cast<Xid>(4));
    CHECK_EQ(pending_after_write.front().paddr, p3.paddr);

    CHECK_EQ(container.delete_snapshot("v", 2), Status::ok);
    const auto after_snap2 = container.pending_queue();
    CHECK_EQ(container.stats().pending_blocks, 2U);
    CHECK_EQ(after_snap2.front().xid, static_cast<Xid>(4));
    CHECK_EQ(container.stats().live_blocks, 2U);
    CHECK_EQ(container.lookup("v", 42, 1)->paddr, p1.paddr);
    CHECK_EQ(container.lookup("v", 42, 4)->paddr, p4.paddr);

    CHECK_EQ(container.delete_snapshot("v", 4), Status::ok);
    CHECK_EQ(container.stats().live_blocks, 2U);
    CHECK_EQ(container.delete_snapshot("v", 1), Status::ok);
    CHECK_EQ(container.stats().live_blocks, 1U);
    CHECK_EQ(container.stats().pending_blocks, 3U);

    PhysicalRange p5;
    CHECK_EQ(container.write_object("v", 42, 5, 1, &p5), Status::ok);
    const auto after_advance = container.pending_queue();
    CHECK_EQ(after_advance.size(), static_cast<std::size_t>(1));
    CHECK_EQ(after_advance.front().xid, static_cast<Xid>(5));
    CHECK_EQ(after_advance.front().paddr, p4.paddr);
    CHECK_EQ(container.stats().pending_blocks, 1U);
    CHECK_EQ(container.stats().free_blocks, 30U);
    CHECK_EQ(container.stats().live_blocks, 1U);
    CHECK(container.verify_space_conservation());

    PhysicalRange p6;
    CHECK_EQ(container.write_object("v", 42, 6, 1, &p6), Status::ok);
    CHECK_EQ(container.pending_queue().size(), static_cast<std::size_t>(1));
    CHECK_EQ(container.pending_queue().front().xid, static_cast<Xid>(6));
    CHECK(container.verify_space_conservation());
}

void test_tombstone_visibility() {
    CowContainer container(16, 1);
    CHECK_EQ(container.add_volume(VolumeConfig{"v", 0, 16}), Status::ok);
    PhysicalRange p1;
    PhysicalRange p2;
    CHECK_EQ(container.write_object("v", 9, 1, 2, &p1), Status::ok);
    CHECK_EQ(container.create_snapshot("v", 1), Status::ok);
    CHECK_EQ(container.write_object("v", 9, 2, 2, &p2), Status::ok);
    CHECK_EQ(container.create_snapshot("v", 2), Status::ok);
    CHECK_EQ(container.delete_object("v", 9, 3), Status::ok);
    CHECK_EQ(container.create_snapshot("v", 3), Status::ok);
    CHECK(!container.lookup("v", 9, 3).has_value());
    CHECK_EQ(container.lookup("v", 9, 2)->paddr, p2.paddr);
    CHECK_EQ(container.lookup("v", 9, 1)->paddr, p1.paddr);
    CHECK_EQ(container.stats().live_blocks, 4U);

    CHECK_EQ(container.delete_snapshot("v", 2), Status::ok);
    CHECK_EQ(container.stats().live_blocks, 2U);
    CHECK_EQ(container.delete_snapshot("v", 1), Status::ok);
    CHECK_EQ(container.stats().live_blocks, 0U);
    CHECK_EQ(container.stats().pending_blocks, 4U);
    CHECK_EQ(container.pending_queue().size(), static_cast<std::size_t>(1));
    CHECK_EQ(container.pending_queue().front().blocks, 4U);
    const auto versions = container.omap_versions("v");
    CHECK_EQ(versions.size(), static_cast<std::size_t>(3));
    CHECK(versions.back().tombstone);
    CHECK(versions.front().reclaimed);
    CHECK(versions[1].reclaimed);
    CHECK(container.verify_space_conservation());
}

void test_reader_delays_reclamation() {
    CowContainer container(16, 1);
    CHECK_EQ(container.add_volume("v", 0, 16), Status::ok);
    PhysicalRange first;
    CHECK_EQ(container.write_object("v", 5, 1, 2, &first), Status::ok);
    CHECK_EQ(container.begin_reader(1), Status::ok);
    PhysicalRange second;
    CHECK_EQ(container.write_object("v", 5, 2, 3, &second), Status::ok);
    CHECK_EQ(container.stats().live_blocks, 5U);
    CHECK_EQ(container.pending_queue().size(), static_cast<std::size_t>(0));
    CHECK_EQ(container.lookup("v", 5, 1)->paddr, first.paddr);
    CHECK(container.verify_space_conservation());

    CHECK_EQ(container.end_reader(1), Status::ok);
    CHECK_EQ(container.stats().live_blocks, 3U);
    CHECK_EQ(container.stats().pending_blocks, 2U);
    CHECK_EQ(container.pending_queue().size(), static_cast<std::size_t>(1));
    CHECK_EQ(container.pending_queue().front().xid, static_cast<Xid>(2));
    CHECK(!container.lookup("v", 5, 1).has_value());
    CHECK(container.verify_space_conservation());
}

void test_checkpoint_restart_conservation() {
    CowContainer container(64, 1);
    CHECK_EQ(container.add_volume("a", 4, 16), Status::ok);
    CHECK_EQ(container.add_volume("b", 4, 16), Status::ok);
    PhysicalRange a1;
    PhysicalRange a2;
    PhysicalRange b1;
    CHECK_EQ(container.write_object("a", 100, 1, 2, &a1), Status::ok);
    CHECK_EQ(container.create_snapshot("a", 1), Status::ok);
    CHECK_EQ(container.write_object("a", 100, 2, 2, &a2), Status::ok);
    CHECK_EQ(container.write_object("b", 200, 1, 3, &b1), Status::ok);
    CHECK_EQ(container.delete_snapshot("a", 1), Status::ok);
    CHECK_EQ(container.create_snapshot("a", 2), Status::ok);
    CHECK(container.verify_space_conservation());

    const auto before = container.stats();
    CHECK_EQ(before.pending_blocks, 2U);
    CHECK_EQ(before.free_blocks, 57U);
    CHECK_EQ(before.live_blocks, 5U);
    CHECK_EQ(container.pending_queue().size(), static_cast<std::size_t>(1));

    const std::string document = container.checkpoint();
    CHECK(!document.empty());
    Status status = Status::internal_error;
    auto restored = CowContainer::restore(document, &status);
    CHECK(restored.has_value());
    CHECK_EQ(status, Status::ok);
    CHECK_EQ(restored->stats().total_blocks, before.total_blocks);
    CHECK_EQ(restored->stats().free_blocks, before.free_blocks);
    CHECK_EQ(restored->stats().pending_blocks, before.pending_blocks);
    CHECK_EQ(restored->stats().live_blocks, before.live_blocks);
    CHECK_EQ(restored->stats().min_live_xid, before.min_live_xid);
    CHECK_EQ(restored->lookup("a", 100, 2)->paddr, a2.paddr);
    CHECK_EQ(restored->lookup("a", 100, 1).has_value(), false);
    CHECK_EQ(restored->lookup("b", 200, 1)->paddr, b1.paddr);
    CHECK_EQ(restored->snapshot_xids("a").size(), static_cast<std::size_t>(1));
    CHECK_EQ(restored->pending_queue().size(), static_cast<std::size_t>(1));
    CHECK(restored->verify_space_conservation());

    const char* temp_root = std::getenv("TMPDIR");
    const std::string checkpoint_path =
        std::string(temp_root != nullptr ? temp_root : ".") +
        "/cowfs_omap_spaceman_checkpoint.bin";
    CHECK_EQ(restored->save_checkpoint_file(checkpoint_path), Status::ok);
    Status load_status = Status::internal_error;
    auto loaded =
        CowContainer::load_checkpoint_file(checkpoint_path, &load_status);
    CHECK(loaded.has_value());
    CHECK_EQ(load_status, Status::ok);
    CHECK_EQ(loaded->stats().free_blocks, before.free_blocks);
    CHECK_EQ(loaded->stats().pending_blocks, before.pending_blocks);
    std::remove(checkpoint_path.c_str());

    CHECK_EQ(restored->delete_snapshot("a", 2), Status::ok);
    PhysicalRange b2;
    CHECK_EQ(restored->write_object("b", 200, 3, 1, &b2), Status::ok);
    PhysicalRange a3;
    CHECK_EQ(restored->write_object("a", 100, 3, 2, &a3), Status::ok);
    CHECK_EQ(restored->pending_queue().size(), static_cast<std::size_t>(1));
    CHECK_EQ(restored->pending_queue().front().xid, static_cast<Xid>(3));
    CHECK_EQ(restored->pending_queue().front().blocks, 5U);
    CHECK_EQ(restored->stats().free_blocks, 56U);
    CHECK_EQ(restored->stats().pending_blocks, 5U);
    CHECK_EQ(restored->stats().live_blocks, 3U);
    CHECK(restored->verify_space_conservation());

    std::string corrupt = document;
    corrupt.back() = static_cast<char>(
        static_cast<unsigned char>(corrupt.back()) ^ 0x80U);
    Status corrupt_status = Status::ok;
    auto rejected = CowContainer::restore(corrupt, &corrupt_status);
    CHECK(!rejected.has_value());
    CHECK_EQ(corrupt_status, Status::checkpoint_checksum);

    CowContainer empty(8, 1);
    const std::string empty_checkpoint = empty.checkpoint();
    Status empty_status = Status::internal_error;
    auto empty_restored = CowContainer::restore(empty_checkpoint, &empty_status);
    CHECK(empty_restored.has_value());
    CHECK_EQ(empty_status, Status::ok);
    CHECK_EQ(empty_restored->stats().free_blocks, 8U);
    CHECK_EQ(empty_restored->stats().volume_count,
             static_cast<std::size_t>(0));
    CHECK(empty_restored->verify_space_conservation());
}

std::uint64_t next_random(std::uint64_t& state) {
    state ^= state << 13U;
    state ^= state >> 7U;
    state ^= state << 17U;
    return state;
}

void test_randomized_reclaim_and_restart() {
    CowContainer container(160, 1);
    CHECK_EQ(container.add_volume("a", 8, 96), Status::ok);
    CHECK_EQ(container.add_volume("b", 8, 96), Status::ok);
    std::uint64_t random_state = UINT64_C(0x9e3779b97f4a7c15);
    Xid clock = 1;
    std::vector<Xid> readers;
    const char* volumes[] = {"a", "b"};

    for (unsigned int step = 0; step < 700U; ++step) {
        const std::uint64_t choice = next_random(random_state) % 100U;
        const std::string volume = volumes[next_random(random_state) % 2U];
        if (choice < 45U) {
            const std::uint64_t oid = next_random(random_state) % 12U;
            const std::uint64_t blocks = 1U + next_random(random_state) % 4U;
            const Xid xid = clock++;
            PhysicalRange range;
            static_cast<void>(
                container.write_object(volume, oid, xid, blocks, &range));
        } else if (choice < 62U) {
            const auto stats = container.volume_stats(volume);
            CHECK(stats.has_value());
            if (stats.has_value()) {
                static_cast<void>(
                    container.create_snapshot(volume, stats->current_xid));
            }
        } else if (choice < 78U) {
            const auto snapshots = container.snapshot_xids(volume);
            if (!snapshots.empty()) {
                const std::size_t index =
                    static_cast<std::size_t>(
                        next_random(random_state) % snapshots.size());
                static_cast<void>(
                    container.delete_snapshot(volume, snapshots[index]));
            }
        } else if (choice < 88U) {
            const std::uint64_t oid = next_random(random_state) % 12U;
            const Xid xid = clock++;
            static_cast<void>(container.delete_object(volume, oid, xid));
        } else if (choice < 94U) {
            const auto stats = container.volume_stats(volume);
            CHECK(stats.has_value());
            if (stats.has_value()) {
                const Xid reader_xid = stats->current_xid;
                if (container.begin_reader(reader_xid) == Status::ok) {
                    readers.push_back(reader_xid);
                }
            }
        } else if (!readers.empty()) {
            const std::size_t index = static_cast<std::size_t>(
                next_random(random_state) % readers.size());
            static_cast<void>(container.end_reader(readers[index]));
            readers.erase(readers.begin() + static_cast<std::ptrdiff_t>(index));
        }

        if ((step % 20U) == 0U) {
            std::string reason;
            if (!container.verify_space_conservation(&reason)) {
                std::cerr << "randomized invariant failure at step " << step
                          << ": " << reason << '\n';
                ++failures;
                return;
            }
        }
        if ((step % 100U) == 99U) {
            const auto before = container.stats();
            Status status = Status::internal_error;
            auto restored = CowContainer::restore(container.checkpoint(),
                                                  &status);
            CHECK(restored.has_value());
            CHECK_EQ(status, Status::ok);
            if (restored.has_value()) {
                CHECK_EQ(restored->stats().free_blocks, before.free_blocks);
                CHECK_EQ(restored->stats().pending_blocks,
                         before.pending_blocks);
                CHECK_EQ(restored->stats().live_blocks, before.live_blocks);
                CHECK(restored->verify_space_conservation());
                container = std::move(*restored);
            }
        }
    }

    for (Xid reader : readers) {
        static_cast<void>(container.end_reader(reader));
    }
    for (const char* volume_name : volumes) {
        const std::string volume = volume_name;
        for (Xid snapshot : container.snapshot_xids(volume)) {
            static_cast<void>(container.delete_snapshot(volume, snapshot));
        }
        const auto stats = container.volume_stats(volume);
        CHECK(stats.has_value());
        if (stats.has_value()) {
            const Xid next_xid = clock++;
            static_cast<void>(container.delete_object(volume, 0, next_xid));
            static_cast<void>(container.reclaim(volume));
        }
    }
    CHECK(container.verify_space_conservation());
}

} // namespace

int main() {
    test_omap_upper_bound_and_tombstone();
    test_spaceman_generational_queue();
    test_quota_reserve_and_borrowing();
    test_snapshot_interval_reclamation();
    test_tombstone_visibility();
    test_reader_delays_reclamation();
    test_checkpoint_restart_conservation();
    test_randomized_reclaim_and_restart();

    if (failures != 0) {
        std::cerr << failures << " test assertion(s) failed\n";
        return 1;
    }
    std::cout << "all OMAP/Spaceman tests passed\n";
    return 0;
}
