#include "raid10/geometry.hpp"
#include "raid10/volume.hpp"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <exception>
#include <iostream>
#include <random>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace {

using raid10::Geometry;
using raid10::Layout;
using raid10::Sector;
using raid10::Volume;

struct TestFailure : std::runtime_error {
    explicit TestFailure(const std::string& message) : std::runtime_error(message) {}
};

int g_failures = 0;

#define CHECK(condition)                                                     \
    do {                                                                     \
        if (!(condition)) {                                                   \
            std::ostringstream out;                                           \
            out << __FILE__ << ':' << __LINE__ << " CHECK(" #condition ")";  \
            throw TestFailure(out.str());                                     \
        }                                                                     \
    } while (false)

std::vector<std::uint8_t> make_truth(Sector sectors, std::uint32_t seed) {
    std::vector<std::uint8_t> data(
        static_cast<std::size_t>(sectors) * raid10::kSectorBytes);
    for (std::size_t i = 0; i < data.size(); ++i) {
        data[i] = static_cast<std::uint8_t>(
            (i * 37u + (i / raid10::kSectorBytes) * 13u + seed) & 0xffu);
    }
    return data;
}

void write_random_range(Volume& volume,
                        std::vector<std::uint8_t>& truth,
                        std::mt19937_64& rng,
                        Sector max_sectors,
                        Sector max_span) {
    if (max_sectors == 0) {
        return;
    }
    Sector span = std::min(max_span, max_sectors);
    Sector length = 1 + static_cast<Sector>(rng() % span);
    Sector start = static_cast<Sector>(rng() % (max_sectors - length + 1));
    std::vector<std::uint8_t> bytes(
        static_cast<std::size_t>(length) * raid10::kSectorBytes);
    for (std::uint8_t& byte : bytes) {
        byte = static_cast<std::uint8_t>(rng() & 0xffu);
    }
    CHECK(volume.write(start, bytes.data(), length));
    std::memcpy(truth.data() +
                    static_cast<std::size_t>(start) * raid10::kSectorBytes,
                bytes.data(), bytes.size());
}

void verify_all_replicas(const Volume& volume,
                         const std::vector<std::uint8_t>& truth) {
    const Geometry& geometry = volume.geometry();
    const unsigned chunk = geometry.chunk_sectors();
    const std::size_t chunk_bytes =
        static_cast<std::size_t>(chunk) * raid10::kSectorBytes;
    for (Sector c = 0; c < geometry.logical_chunks(); ++c) {
        const auto replicas = geometry.map_chunk(c);
        CHECK(replicas.size() == geometry.copies());
        for (const auto& replica : replicas) {
            const std::uint8_t* member =
                volume.member_sector(replica.disk, replica.chunk * chunk);
            CHECK(member != nullptr);
            CHECK(std::memcmp(member,
                              truth.data() +
                                  static_cast<std::size_t>(c) * chunk_bytes,
                              chunk_bytes) == 0);
        }
    }
}

void verify_full_read(Volume& volume,
                      const std::vector<std::uint8_t>& truth) {
    std::vector<std::uint8_t> observed(truth.size(), 0);
    CHECK(volume.read(0, observed.data(), volume.logical_sectors()));
    CHECK(std::memcmp(observed.data(), truth.data(), truth.size()) == 0);
}

void geometry_checks(Layout layout,
                     unsigned disks,
                     unsigned copies,
                     unsigned chunk,
                     Sector member_chunks) {
    Geometry geometry(layout, disks, copies, chunk,
                      member_chunks * chunk);
    CHECK(geometry.disks() == disks);
    CHECK(geometry.copies() == copies);
    CHECK(geometry.near_copies() * geometry.far_copies() == copies);

    const Sector total_chunks = geometry.logical_chunks();
    const Sector used = geometry.member_used_chunks();
    CHECK(total_chunks > 0);
    CHECK(used <= geometry.member_chunks());
    CHECK(geometry.stride_chunks() > 0);

    std::vector<std::uint8_t> occupied(
        static_cast<std::size_t>(disks) * used, 0);
    Sector mapped = 0;

    for (Sector c = 0; c < total_chunks; ++c) {
        const auto replicas = geometry.map_chunk(c);
        CHECK(replicas.size() == copies);

        std::set<unsigned> disk_set;
        for (const auto& replica : replicas) {
            CHECK(replica.disk < disks);
            CHECK(replica.chunk < used);
            CHECK(disk_set.insert(replica.disk).second);
            const std::size_t index =
                static_cast<std::size_t>(replica.disk) * used + replica.chunk;
            CHECK(occupied[index] == 0);
            occupied[index] = 1;
            ++mapped;
        }

        for (unsigned offset = 0; offset < chunk; ++offset) {
            const Sector logical = c * chunk + offset;
            const auto all = geometry.map(logical);
            CHECK(all.size() == copies);
            for (unsigned i = 0; i < copies; ++i) {
                CHECK(all[i].disk == replicas[i].disk);
                CHECK(all[i].sector == replicas[i].chunk * chunk + offset);
                const auto solo = geometry.map_copy(logical, i);
                CHECK(solo.disk == all[i].disk);
                CHECK(solo.sector == all[i].sector);
                const auto inverse =
                    geometry.inverse(all[i].disk, all[i].sector);
                CHECK(inverse.has_value());
                CHECK(*inverse == logical);
            }
        }
    }
    CHECK(mapped == total_chunks * copies);

    /* Mirror slots and physical row collisions must be impossible. */
    for (Sector c = 0; c < total_chunks; ++c) {
        const auto replicas = geometry.map_chunk(c);
        for (unsigned i = 0; i < replicas.size(); ++i) {
            CHECK(geometry.replica_on_disk(c, replicas[i].disk).has_value());
        }
    }

    /* Rows outside the used area are not part of the mapping. */
    for (unsigned disk = 0; disk < disks; ++disk) {
        Sector probe = geometry.member_used_sectors();
        if (probe < geometry.member_sectors()) {
            CHECK(!geometry.inverse(disk, probe).has_value());
        }
    }
}

void geometry_matrix() {
    const std::vector<unsigned> chunk_sizes{8, 32};
    const std::vector<Sector> member_chunks{65, 96};
    for (unsigned disks : {3u, 4u, 5u}) {
        for (unsigned copies = 2; copies <= std::min(3u, disks); ++copies) {
            for (Layout layout : {Layout::Near, Layout::Far, Layout::Offset}) {
                for (unsigned chunk : chunk_sizes) {
                    for (Sector member : member_chunks) {
                        geometry_checks(layout, disks, copies, chunk, member);
                    }
                }
            }
        }
    }

    /* Generality beyond the required matrix: minimum N and larger K. */
    for (unsigned disks : {2u, 6u}) {
        for (unsigned copies = 2; copies <= std::min(3u, disks); ++copies) {
            for (Layout layout : {Layout::Near, Layout::Far, Layout::Offset}) {
                geometry_checks(layout, disks, copies, 8, 65);
            }
        }
    }
    for (unsigned copies : {4u, 5u}) {
        for (Layout layout : {Layout::Near, Layout::Far, Layout::Offset}) {
            geometry_checks(layout, 5, copies, 8, 65);
        }
    }
}

void mapping_cross_stripe_random() {
    std::mt19937_64 rng(0x5a5a1234ULL);
    for (unsigned disks : {3u, 4u, 5u}) {
        for (unsigned copies = 2; copies <= std::min(3u, disks); ++copies) {
            for (Layout layout : {Layout::Near, Layout::Far, Layout::Offset}) {
                Geometry geometry(layout, disks, copies, 16, 65 * 16);
                for (unsigned i = 0; i < 600; ++i) {
                    const Sector logical =
                        static_cast<Sector>(rng() % geometry.logical_sectors());
                    const auto replicas = geometry.map(logical);
                    CHECK(replicas.size() == copies);
                    for (const auto& replica : replicas) {
                        const auto inverse =
                            geometry.inverse(replica.disk, replica.sector);
                        CHECK(inverse.has_value());
                        CHECK(*inverse == logical);
                    }
                }
            }
        }
    }
}

void kernel_geometry_vectors() {
    {
        Geometry far(Layout::Far, 4, 2, 8, 64 * 8);
        CHECK(far.logical_chunks() == 128);
        CHECK(far.member_used_chunks() == 64);
        CHECK(far.stride_chunks() == 32);
        const auto c0 = far.map_chunk(0);
        CHECK(c0.size() == 2);
        CHECK(c0[0].disk == 0 && c0[0].chunk == 0);
        CHECK(c0[1].disk == 1 && c0[1].chunk == 32);
        const auto c4 = far.map_chunk(4);
        CHECK(c4[0].disk == 0 && c4[0].chunk == 1);
        CHECK(c4[1].disk == 1 && c4[1].chunk == 33);
    }
    {
        Geometry offset(Layout::Offset, 4, 2, 8, 64 * 8);
        CHECK(offset.stride_chunks() == 1);
        const auto c0 = offset.map_chunk(0);
        CHECK(c0[0].disk == 0 && c0[0].chunk == 0);
        CHECK(c0[1].disk == 1 && c0[1].chunk == 1);
        const auto c1 = offset.map_chunk(1);
        CHECK(c1[0].disk == 1 && c1[0].chunk == 0);
        CHECK(c1[1].disk == 2 && c1[1].chunk == 1);
        const auto c4 = offset.map_chunk(4);
        CHECK(c4[0].disk == 0 && c4[0].chunk == 2);
        CHECK(c4[1].disk == 1 && c4[1].chunk == 3);
    }
    {
        /* Odd member count exercises the near-copy wrap row. */
        Geometry near(Layout::Near, 5, 2, 8, 64 * 8);
        CHECK(near.logical_chunks() == 160);
        CHECK(near.member_used_chunks() == 64);
        const auto c2 = near.map_chunk(2);
        CHECK(c2[0].disk == 4 && c2[0].chunk == 0);
        CHECK(c2[1].disk == 0 && c2[1].chunk == 1);
    }
    {
        /* Odd member count with three far copies. */
        Geometry far(Layout::Far, 5, 3, 8, 64 * 8);
        CHECK(far.logical_chunks() == 105);
        CHECK(far.member_used_chunks() == 63);
        CHECK(far.stride_chunks() == 21);
        const auto c0 = far.map_chunk(0);
        CHECK(c0[0].disk == 0 && c0[0].chunk == 0);
        CHECK(c0[1].disk == 1 && c0[1].chunk == 21);
        CHECK(c0[2].disk == 2 && c0[2].chunk == 42);
    }
    {
        Geometry mirror(Layout::Near, 2, 2, 8, 64 * 8);
        CHECK(mirror.logical_chunks() == 64);
        CHECK(mirror.stride_chunks() == 64);
        const auto c0 = mirror.map_chunk(0);
        CHECK(c0[0].disk == 0 && c0[0].chunk == 0);
        CHECK(c0[1].disk == 1 && c0[1].chunk == 0);
    }
}

void volume_round_trip(Layout layout,
                       unsigned disks,
                       unsigned copies,
                       unsigned chunk,
                       Sector member_chunks) {
    Volume volume(layout, disks, copies, chunk, member_chunks * chunk);
    std::vector<std::uint8_t> truth =
        make_truth(volume.logical_sectors(), disks * 17 + copies * 5);

    CHECK(volume.write(0, truth.data(), volume.logical_sectors()));
    CHECK(!volume.last_operation_degraded());
    verify_full_read(volume, truth);
    verify_all_replicas(volume, truth);

    std::mt19937_64 rng(0xabcdef0123456789ULL ^ disks ^ (copies << 8) ^
                        static_cast<unsigned>(layout));
    for (unsigned i = 0; i < 120; ++i) {
        write_random_range(volume, truth, rng, volume.logical_sectors(),
                           4 * chunk + 3);
    }
    verify_full_read(volume, truth);
    verify_all_replicas(volume, truth);
}

void volume_matrix() {
    for (unsigned disks : {3u, 4u, 5u}) {
        for (unsigned copies = 2; copies <= std::min(3u, disks); ++copies) {
            for (Layout layout : {Layout::Near, Layout::Far, Layout::Offset}) {
                volume_round_trip(layout, disks, copies, 8, 65);
            }
        }
    }
}

void degraded_read_boundary(Layout layout, unsigned disks, unsigned copies) {
    Volume volume(layout, disks, copies, 8, 65 * 8);
    std::vector<std::uint8_t> truth =
        make_truth(volume.logical_sectors(), 7 + copies);
    CHECK(volume.write(0, truth.data(), volume.logical_sectors()));

    const auto replicas = volume.geometry().map_chunk(0);
    for (unsigned i = 0; i + 1 < copies; ++i) {
        volume.fail(replicas[i].disk);
    }

    verify_full_read(volume, truth);
    CHECK(volume.last_operation_degraded());

    volume.fail(replicas[copies - 1].disk);
    CHECK(!volume.read(0, truth.data(), 1));
}

void degraded_matrix() {
    for (Layout layout : {Layout::Near, Layout::Far, Layout::Offset}) {
        degraded_read_boundary(layout, 4, 2);
        degraded_read_boundary(layout, 5, 3);
        degraded_read_boundary(layout, 3, 2);
    }
}

void bad_sector_avoidance() {
    Volume volume(Layout::Far, 4, 2, 8, 65 * 8);
    std::vector<std::uint8_t> truth =
        make_truth(volume.logical_sectors(), 99);
    CHECK(volume.write(0, truth.data(), volume.logical_sectors()));

    const Sector chunk = 4;
    const auto replicas = volume.geometry().map_chunk(chunk);
    const unsigned bad_disk = replicas[0].disk;
    const unsigned good_disk = replicas[1].disk;
    const Sector bad_physical =
        replicas[0].chunk * volume.geometry().chunk_sectors() + 2;
    volume.mark_bad_sector(bad_disk, bad_physical, 2);
    volume.set_head(bad_disk, bad_physical);
    volume.set_head(good_disk, bad_physical + 100000);

    const Sector logical = chunk * volume.geometry().chunk_sectors() + 2;
    std::vector<std::uint8_t> observed(2 * raid10::kSectorBytes, 0);
    CHECK(volume.read(logical, observed.data(), 2));
    CHECK(std::memcmp(observed.data(),
                      truth.data() +
                          static_cast<std::size_t>(logical) *
                              raid10::kSectorBytes,
                      observed.size()) == 0);
    CHECK(volume.last_read_disks().size() == 1);
    CHECK(volume.last_read_disks().front() == good_disk);

    /* A whole-chunk read may use both members, but never the bad sectors. */
    std::vector<std::uint8_t> whole(
        static_cast<std::size_t>(volume.geometry().chunk_sectors()) *
        raid10::kSectorBytes);
    CHECK(volume.read(chunk * volume.geometry().chunk_sectors(),
                      whole.data(), volume.geometry().chunk_sectors()));
    CHECK(std::memcmp(whole.data(),
                      truth.data() +
                          static_cast<std::size_t>(chunk) *
                              volume.geometry().chunk_sectors() *
                              raid10::kSectorBytes,
                      whole.size()) == 0);
}

void bad_sector_write_then_resync() {
    Volume volume(Layout::Near, 4, 2, 8, 48 * 8);
    std::vector<std::uint8_t> truth =
        make_truth(volume.logical_sectors(), 1717);
    CHECK(volume.write(0, truth.data(), volume.logical_sectors()));

    const Sector chunk = 3;
    const auto replicas = volume.geometry().map_chunk(chunk);
    const std::uint32_t bad_disk = replicas[1].disk;
    const Sector chunk_sectors = volume.geometry().chunk_sectors();
    volume.mark_bad_sector(
        bad_disk, replicas[1].chunk * chunk_sectors + 1, 1);

    std::vector<std::uint8_t> fresh(
        static_cast<std::size_t>(chunk_sectors) * raid10::kSectorBytes);
    for (std::uint8_t& byte : fresh) {
        byte = 0xc3;
    }
    const Sector logical = chunk * chunk_sectors;
    CHECK(volume.write(logical, fresh.data(), chunk_sectors));
    CHECK(volume.last_operation_degraded());
    std::memcpy(truth.data() +
                    static_cast<std::size_t>(logical) *
                        raid10::kSectorBytes,
                fresh.data(), fresh.size());
    CHECK(!volume.member_chunk_valid(bad_disk, chunk));

    volume.clear_bad_sectors(bad_disk);
    CHECK(volume.begin_resync());
    volume.run_resync();
    verify_all_replicas(volume, truth);
}

void nearest_head_selection() {
    Volume volume(Layout::Near, 4, 2, 8, 65 * 8);
    std::vector<std::uint8_t> truth =
        make_truth(volume.logical_sectors(), 123);
    CHECK(volume.write(0, truth.data(), volume.logical_sectors()));

    const Sector chunk = 9;
    const auto replicas = volume.geometry().map_chunk(chunk);
    const Sector logical = chunk * volume.geometry().chunk_sectors();
    std::vector<std::uint8_t> observed(volume.geometry().chunk_sectors() *
                                       raid10::kSectorBytes);

    volume.set_head(replicas[0].disk, 10);
    volume.set_head(replicas[1].disk, 500000);
    CHECK(volume.read(logical, observed.data(),
                      volume.geometry().chunk_sectors()));
    CHECK(volume.last_read_disks().front() == replicas[0].disk);

    volume.set_head(replicas[0].disk, 500000);
    volume.set_head(replicas[1].disk, replicas[1].chunk *
                                           volume.geometry().chunk_sectors());
    CHECK(volume.read(logical, observed.data(),
                      volume.geometry().chunk_sectors()));
    CHECK(volume.last_read_disks().front() == replicas[1].disk);
}

void recovery_with_concurrent_writes(Layout layout,
                                     unsigned disks,
                                     unsigned copies) {
    Volume volume(layout, disks, copies, 8, 48 * 8);
    std::vector<std::uint8_t> truth =
        make_truth(volume.logical_sectors(), 2024 + copies);
    CHECK(volume.write(0, truth.data(), volume.logical_sectors()));

    const std::uint32_t target =
        volume.geometry().map_chunk(1)[0].disk;
    volume.fail(target);
    volume.replace(target);
    for (Sector c = 0; c < volume.geometry().logical_chunks(); ++c) {
        if (volume.geometry().replica_on_disk(c, target).has_value()) {
            CHECK(!volume.member_chunk_valid(target, c));
        }
    }
    CHECK(volume.begin_recovery(target));

    std::mt19937_64 rng(0xfeedfaceULL + disks * 31 + copies);
    unsigned iterations = 0;
    while (volume.recovery_active()) {
        Sector step = 1 + static_cast<Sector>(rng() % 7);
        volume.recovery_step(step);
        ++iterations;

        /*
         * Dirty a stripe that the recovery cursor has not passed yet.  A
         * full-chunk write also makes the replacement copy valid immediately,
         * so a later stale sync must not clobber it.
         */
        const Sector scanned = volume.recovery_stats().chunks_scanned;
        const Sector dirty_chunk =
            std::min(scanned + 2, volume.geometry().logical_chunks() - 1);
        const Sector logical =
            dirty_chunk * volume.geometry().chunk_sectors();
        std::vector<std::uint8_t> fresh(
            static_cast<std::size_t>(volume.geometry().chunk_sectors()) *
            raid10::kSectorBytes);
        for (std::uint8_t& byte : fresh) {
            byte = static_cast<std::uint8_t>(rng() & 0xffu);
        }
        CHECK(volume.write(logical, fresh.data(),
                            volume.geometry().chunk_sectors()));
        std::memcpy(truth.data() +
                        static_cast<std::size_t>(logical) *
                            raid10::kSectorBytes,
                    fresh.data(), fresh.size());

        if ((iterations % 3) == 0) {
            write_random_range(volume, truth, rng, volume.logical_sectors(),
                               volume.geometry().chunk_sectors() + 3);
        }
    }

    verify_full_read(volume, truth);
    verify_all_replicas(volume, truth);
    const auto& stats = volume.recovery_stats();
    CHECK(stats.chunks_rebuilt > 0);
    CHECK(stats.chunks_unrecoverable == 0);
    CHECK(stats.chunks_scanned == volume.geometry().logical_chunks());
}

void recovery_matrix() {
    recovery_with_concurrent_writes(Layout::Near, 3, 2);
    recovery_with_concurrent_writes(Layout::Far, 4, 2);
    recovery_with_concurrent_writes(Layout::Offset, 5, 3);
    recovery_with_concurrent_writes(Layout::Far, 5, 2);
}

void recovery_threaded() {
    Volume volume(Layout::Far, 4, 2, 8, 48 * 8);
    std::vector<std::uint8_t> truth =
        make_truth(volume.logical_sectors(), 555);
    CHECK(volume.write(0, truth.data(), volume.logical_sectors()));

    const std::uint32_t target = volume.geometry().map_chunk(0)[1].disk;
    volume.fail(target);
    volume.replace(target);
    CHECK(volume.begin_recovery(target));

    const Sector chunk = volume.geometry().chunk_sectors();
    const Sector first = 5 * chunk;
    const Sector sectors = 12 * chunk;
    std::vector<std::uint8_t> replacement(
        static_cast<std::size_t>(sectors) * raid10::kSectorBytes);
    for (std::size_t i = 0; i < replacement.size(); ++i) {
        replacement[i] = static_cast<std::uint8_t>((i * 7 + 3) & 0xffu);
    }

    std::atomic<bool> write_done{false};
    std::atomic<bool> write_ok{false};
    std::thread writer([&] {
        write_ok.store(volume.write(first, replacement.data(), sectors));
        write_done.store(true);
    });
    while (!write_done.load()) {
        volume.recovery_step(1);
    }
    writer.join();
    CHECK(write_ok.load());
    volume.run_recovery();

    std::memcpy(truth.data() +
                    static_cast<std::size_t>(first) * raid10::kSectorBytes,
                replacement.data(), replacement.size());
    verify_full_read(volume, truth);
    verify_all_replicas(volume, truth);
}

void corrupt_replica(Volume& volume,
                     Sector logical_chunk,
                     unsigned replica,
                     std::uint8_t mask) {
    const auto replicas = volume.geometry().map_chunk(logical_chunk);
    const Sector chunk = volume.geometry().chunk_sectors();
    std::uint8_t* data = volume.member_sector(
        replicas[replica].disk, replicas[replica].chunk * chunk);
    CHECK(data != nullptr);
    for (unsigned sector = 0; sector < chunk; ++sector) {
        data[static_cast<std::size_t>(sector) * raid10::kSectorBytes] ^= mask;
    }
}

void resync_repairs_silent_corruption(Layout layout,
                                      unsigned disks,
                                      unsigned copies,
                                      bool interleave_writes) {
    Volume volume(layout, disks, copies, 8, 56 * 8);
    std::vector<std::uint8_t> truth =
        make_truth(volume.logical_sectors(), 31337 + copies);
    CHECK(volume.write(0, truth.data(), volume.logical_sectors()));

    const Sector chunks = volume.geometry().logical_chunks();
    std::vector<Sector> damaged{3 % chunks, 11 % chunks, (chunks / 2) % chunks};
    std::sort(damaged.begin(), damaged.end());
    damaged.erase(std::unique(damaged.begin(), damaged.end()), damaged.end());

    unsigned replica_to_corrupt = copies >= 3 ? 1u : 0u;
    for (Sector c : damaged) {
        corrupt_replica(volume, c, replica_to_corrupt, 0x5a);
    }
    /* Also corrupt a different slot on one chunk when K >= 3. */
    if (copies >= 3) {
        corrupt_replica(volume, damaged.back(), 2, 0xa5);
    }

    CHECK(volume.begin_resync());
    std::mt19937_64 rng(0x123456789ULL + copies * 7 + disks);
    unsigned iterations = 0;
    while (volume.resync_active()) {
        volume.resync_step(1 + static_cast<Sector>(rng() % 4));
        ++iterations;
        if (interleave_writes && (iterations % 3) == 0) {
            write_random_range(volume, truth, rng, volume.logical_sectors(),
                               2 * volume.geometry().chunk_sectors());
        }
    }

    verify_full_read(volume, truth);
    verify_all_replicas(volume, truth);
    CHECK(volume.resync_stats().chunks_mismatched > 0);
    CHECK(volume.resync_stats().copies_repaired > 0);
    CHECK(volume.resync_stats().chunks_unrecoverable == 0);
}

void resync_matrix() {
    resync_repairs_silent_corruption(Layout::Near, 4, 2, false);
    resync_repairs_silent_corruption(Layout::Far, 4, 2, false);
    resync_repairs_silent_corruption(Layout::Offset, 5, 3, false);
    resync_repairs_silent_corruption(Layout::Far, 4, 3, true);
    resync_repairs_silent_corruption(Layout::Near, 5, 3, true);
}

void resync_rebuilds_invalid_copy() {
    Volume volume(Layout::Offset, 5, 3, 8, 56 * 8);
    std::vector<std::uint8_t> truth =
        make_truth(volume.logical_sectors(), 4242);
    CHECK(volume.write(0, truth.data(), volume.logical_sectors()));

    const std::uint32_t target = volume.geometry().map_chunk(2)[1].disk;
    volume.fail(target);
    volume.replace(target);
    CHECK(volume.begin_resync());
    volume.run_resync();
    for (Sector c = 0; c < volume.geometry().logical_chunks(); ++c) {
        CHECK(volume.member_chunk_valid(target, c));
    }
    verify_full_read(volume, truth);
    verify_all_replicas(volume, truth);
    CHECK(volume.resync_stats().copies_repaired > 0);
}

void transient_offline_is_recovered() {
    Volume volume(Layout::Far, 4, 2, 8, 48 * 8);
    std::vector<std::uint8_t> truth =
        make_truth(volume.logical_sectors(), 8080);
    CHECK(volume.write(0, truth.data(), volume.logical_sectors()));

    const std::uint32_t target = volume.geometry().map_chunk(0)[0].disk;
    volume.fail(target);

    const Sector chunk_sectors = volume.geometry().chunk_sectors();
    std::vector<std::uint8_t> fresh(
        static_cast<std::size_t>(chunk_sectors) * raid10::kSectorBytes);
    for (std::uint8_t& byte : fresh) {
        byte = 0x6d;
    }
    CHECK(volume.write(0, fresh.data(), chunk_sectors));
    std::memcpy(truth.data(), fresh.data(), fresh.size());

    volume.set_online(target, true);
    CHECK(!volume.member_chunk_valid(target, 0));

    CHECK(volume.begin_recovery(target));
    volume.run_recovery();
    verify_full_read(volume, truth);
    verify_all_replicas(volume, truth);
}

void run(const std::string& name, void (*test)()) {
    try {
        test();
        std::cout << "[PASS] " << name << '\n';
    } catch (const std::exception& error) {
        ++g_failures;
        std::cout << "[FAIL] " << name << ": " << error.what() << '\n';
    }
}

}  // namespace

int main() {
    run("kernel geometry vectors", kernel_geometry_vectors);
    run("geometry matrix", geometry_matrix);
    run("cross-stripe random inverse", mapping_cross_stripe_random);
    run("volume round trips", volume_matrix);
    run("degraded read boundaries", degraded_matrix);
    run("bad-sector avoidance", bad_sector_avoidance);
    run("bad-sector write then resync", bad_sector_write_then_resync);
    run("nearest head selection", nearest_head_selection);
    run("recovery with concurrent writes", recovery_matrix);
    run("recovery threaded", recovery_threaded);
    run("resync silent corruption", resync_matrix);
    run("resync rebuilds invalid copy", resync_rebuilds_invalid_copy);
    run("transient offline recovery", transient_offline_is_recovered);

    if (g_failures != 0) {
        std::cout << g_failures << " test(s) failed\n";
        return 1;
    }
    std::cout << "all tests passed\n";
    return 0;
}
