#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace cowfs {

using Xid = std::uint64_t;
using Oid = std::uint64_t;

enum class Status {
    ok = 0,
    invalid_argument,
    invalid_xid,
    invalid_watermark,
    duplicate_key,
    duplicate_snapshot,
    snapshot_not_found,
    volume_already_exists,
    volume_not_found,
    reserve_exceeds_quota,
    reserve_overcommit,
    quota_exceeded,
    reserve_borrow_denied,
    no_space,
    range_not_allocated,
    range_in_use,
    checkpoint_invalid,
    checkpoint_checksum,
    io_error,
    internal_error,
};

[[nodiscard]] std::string_view status_name(Status status) noexcept;

struct PhysicalRange {
    std::uint64_t paddr = 0;
    std::uint64_t blocks = 0;
};

[[nodiscard]] inline bool operator==(const PhysicalRange& lhs,
                                     const PhysicalRange& rhs) noexcept {
    return lhs.paddr == rhs.paddr && lhs.blocks == rhs.blocks;
}
[[nodiscard]] inline bool operator!=(const PhysicalRange& lhs,
                                     const PhysicalRange& rhs) noexcept {
    return !(lhs == rhs);
}

[[nodiscard]] bool range_contains(const PhysicalRange& outer,
                                  const PhysicalRange& inner) noexcept;
[[nodiscard]] bool ranges_overlap(const PhysicalRange& lhs,
                                  const PhysicalRange& rhs) noexcept;

struct OmapKey {
    Oid oid = 0;
    Xid xid = 0;
};

[[nodiscard]] bool operator<(const OmapKey& lhs, const OmapKey& rhs) noexcept;
[[nodiscard]] bool operator==(const OmapKey& lhs, const OmapKey& rhs) noexcept;

struct OmapVersion {
    OmapKey key;
    PhysicalRange physical;
    bool tombstone = false;
    bool reclaimed = false;
};

/*
 * A logically immutable, versioned (oid, xid) object map.  The map retains
 * every inserted version; callers decide when a version can be marked
 * reclaimed.  Snapshot lookup is upper_bound based: it returns the newest
 * version whose xid is <= the requested snapshot xid.
 */
class OmapIndex {
public:
    Status add_version(Oid oid, Xid xid, std::uint64_t paddr,
                       std::uint64_t blocks);
    Status add_tombstone(Oid oid, Xid xid);

    /*
     * Returns the mapping visible at snap_xid.  A tombstone, a missing object,
     * or a version already marked reclaimed yields std::nullopt.
     */
    [[nodiscard]] std::optional<PhysicalRange> lookup(Oid oid,
                                                      Xid snap_xid) const;
    [[nodiscard]] const OmapVersion* find_exact(Oid oid, Xid xid) const;

    [[nodiscard]] std::vector<OmapVersion> history(Oid oid) const;
    [[nodiscard]] std::vector<OmapVersion> versions() const;
    [[nodiscard]] std::size_t version_count() const noexcept;

    Status add_snapshot(Xid xid);
    Status remove_snapshot(Xid xid);
    [[nodiscard]] bool has_snapshot(Xid xid) const noexcept;
    [[nodiscard]] const std::set<Xid>& snapshots() const noexcept;

    /*
     * Computes physical versions that are not visible from any live snapshot,
     * any additional reader xid, or the current state at current_xid.
     * Reclaimed physical versions are never returned.
     */
    [[nodiscard]] std::vector<OmapVersion> unreachable_versions(
        Xid current_xid,
        const std::set<Xid>& additional_readers = {}) const;

    /*
     * Marks a physical version as reclaimed after its range has been handed to
     * Spaceman.  This is intentionally idempotent conservatively: a duplicate
     * mark returns duplicate_key.
     */
    Status mark_reclaimed(Oid oid, Xid xid);

private:
    std::map<OmapKey, OmapVersion> versions_;
    std::set<Xid> snapshots_;
};

struct FreeQueueEntry {
    Xid xid = 0;
    std::uint64_t paddr = 0;
    std::uint64_t blocks = 0;
};

[[nodiscard]] inline bool operator==(const FreeQueueEntry& lhs,
                                     const FreeQueueEntry& rhs) noexcept {
    return lhs.xid == rhs.xid && lhs.paddr == rhs.paddr &&
           lhs.blocks == rhs.blocks;
}
[[nodiscard]] inline bool operator!=(const FreeQueueEntry& lhs,
                                     const FreeQueueEntry& rhs) noexcept {
    return !(lhs == rhs);
}

struct SpacemanStats {
    std::uint64_t total_blocks = 0;
    std::uint64_t free_blocks = 0;
    std::uint64_t pending_blocks = 0;
    std::uint64_t allocated_blocks = 0;
    std::size_t free_extent_count = 0;
    std::size_t pending_group_count = 0;
    std::size_t pending_entry_count = 0;
};

/*
 * A block allocator with a two-stage free queue.  Released ranges are first
 * placed in the pending (Internal Pool) queue keyed by release xid.  They move
 * into the main free extents only after min_live_xid is strictly greater than
 * the release xid.  Pending blocks cannot satisfy allocations.
 */
class Spaceman {
public:
    explicit Spaceman(std::uint64_t total_blocks = 0);

    [[nodiscard]] std::uint64_t total_blocks() const noexcept;
    [[nodiscard]] std::uint64_t free_blocks() const noexcept;
    [[nodiscard]] std::uint64_t pending_blocks() const noexcept;
    [[nodiscard]] std::uint64_t allocated_blocks() const noexcept;
    [[nodiscard]] Xid min_live_xid() const noexcept;
    [[nodiscard]] std::uint64_t main_pool_blocks() const noexcept {
        return free_blocks();
    }
    [[nodiscard]] std::uint64_t internal_pool_blocks() const noexcept {
        return pending_blocks();
    }

    [[nodiscard]] SpacemanStats stats() const noexcept;
    [[nodiscard]] std::vector<PhysicalRange> free_extents() const;
    [[nodiscard]] std::vector<PhysicalRange> allocated_extents() const;
    [[nodiscard]] std::vector<FreeQueueEntry> pending_queue() const;

    Status allocate(std::uint64_t blocks, PhysicalRange& out);
    Status release(Xid release_xid, const PhysicalRange& range);

    /*
     * Advances the container safety watermark.  It may stay equal but must
     * never move backwards.  Crossing a pending release xid drains that group
     * into the main free extents.
     */
    Status advance_live_xid(Xid new_min_live_xid);

    [[nodiscard]] bool check_invariants(std::string* reason = nullptr) const;

    [[nodiscard]] std::string checkpoint() const;
    [[nodiscard]] static std::optional<Spaceman> restore(
        std::string_view checkpoint, Status* error = nullptr);

private:
    using ExtentMap = std::map<std::uint64_t, std::uint64_t>; // start -> end

    std::uint64_t total_blocks_ = 0;
    std::uint64_t free_blocks_ = 0;
    std::uint64_t pending_blocks_ = 0;
    Xid min_live_xid_ = 0;
    ExtentMap free_extents_;
    ExtentMap allocated_extents_;
    std::map<Xid, ExtentMap> pending_extents_;

    Status drain_pending();
};

struct VolumeConfig {
    std::string name;
    std::uint64_t reserve_blocks = 0;
    std::uint64_t quota_blocks = 0;
};

struct VolumeStats {
    std::string name;
    std::uint64_t reserve_blocks = 0;
    std::uint64_t quota_blocks = 0;
    std::uint64_t used_blocks = 0;
    std::uint64_t current_xid = 0;
    std::size_t live_version_count = 0;
    std::size_t snapshot_count = 0;
};

struct ContainerStats {
    std::uint64_t block_size = 0;
    std::uint64_t total_blocks = 0;
    std::uint64_t free_blocks = 0;
    std::uint64_t pending_blocks = 0;
    std::uint64_t live_blocks = 0;
    std::size_t volume_count = 0;
    std::size_t snapshot_count = 0;
    Xid min_live_xid = 0;
};

struct AllocationAvailability {
    bool allowed = false;
    std::uint64_t quota_remaining = 0;
    /*
     * Physical free blocks left after protecting every other volume's
     * unallocated reserve.  This is the amount this volume may consume without
     * endangering another volume's reserve guarantee.
     */
    std::uint64_t borrowable_blocks = 0;
    std::uint64_t max_blocks = 0; // min(quota_remaining, borrowable_blocks)
};

/*
 * Integrated APFS-style container runtime.  It owns the container Spaceman,
 * per-volume OMAPs and snapshots, and performs quota/reserve arbitration.
 *
 * Xids are caller supplied and must be monotonically nondecreasing per volume.
 * Snapshots must be created at the volume's current xid; this is what makes
 * later interval reclamation safe.  Physical release is recorded at the
 * volume's current xid and becomes allocatable only after the container
 * watermark advances past it.
 */
class CowContainer {
public:
    explicit CowContainer(std::uint64_t total_blocks,
                          std::uint64_t block_size = 4096);

    [[nodiscard]] std::uint64_t total_blocks() const noexcept;
    [[nodiscard]] std::uint64_t block_size() const noexcept;
    [[nodiscard]] std::uint64_t min_live_xid() const noexcept;
    [[nodiscard]] ContainerStats stats() const noexcept;

    Status add_volume(const VolumeConfig& config);
    Status add_volume(std::string name, std::uint64_t reserve_blocks,
                      std::uint64_t quota_blocks);
    Status add_volume_bytes(std::string name, std::uint64_t reserve_bytes,
                            std::uint64_t quota_bytes);

    [[nodiscard]] std::optional<VolumeStats> volume_stats(
        std::string_view name) const;
    [[nodiscard]] AllocationAvailability availability(
        std::string_view name, std::uint64_t blocks) const;

    /*
     * Allocates a fresh physical extent and inserts a new (oid, xid) version.
     * The old version is never overwritten.  out, if supplied, receives the
     * allocated extent even though it can also be recovered through lookup.
     */
    Status write_object(std::string_view volume, Oid oid, Xid xid,
                        std::uint64_t blocks, PhysicalRange* out = nullptr);
    Status write_version(std::string_view volume, Oid oid, Xid xid,
                         std::uint64_t blocks, PhysicalRange* out = nullptr) {
        return write_object(volume, oid, xid, blocks, out);
    }

    /*
     * Inserts a tombstone.  The physical extent of the previously visible
     * version is reclaimed only when no live snapshot can still observe it.
     */
    Status delete_object(std::string_view volume, Oid oid, Xid xid);

    Status create_snapshot(std::string_view volume, Xid xid);
    Status delete_snapshot(std::string_view volume, Xid xid);
    [[nodiscard]] std::vector<Xid> snapshot_xids(
        std::string_view volume) const;

    [[nodiscard]] std::optional<PhysicalRange> lookup(
        std::string_view volume, Oid oid, Xid snap_xid) const;
    [[nodiscard]] std::vector<OmapVersion> omap_versions(
        std::string_view volume) const;

    [[nodiscard]] std::vector<FreeQueueEntry> pending_queue() const;
    [[nodiscard]] std::vector<PhysicalRange> free_extents() const;
    [[nodiscard]] const Spaceman& spaceman() const noexcept;

    /*
     * Readers are optional long-lived transaction readers (for example an
     * in-flight backup) that participate in the container safety watermark.
     */
    Status begin_reader(Xid xid);
    Status end_reader(Xid xid);

    /*
     * Applies all currently unreachable OMAP physical versions to Spaceman.
     * Normal writes, deletes, and snapshot deletions call this automatically.
     */
    Status reclaim(std::string_view volume);

    [[nodiscard]] bool verify_space_conservation(
        std::string* reason = nullptr) const;

    /*
     * Binary, self-checking checkpoint with an outer FNV-1a checksum.  The
     * embedded Spaceman checkpoint is independently checksummed as well.
     */
    [[nodiscard]] std::string checkpoint() const;
    [[nodiscard]] static std::optional<CowContainer> restore(
        std::string_view checkpoint, Status* error = nullptr);

    Status save_checkpoint_file(const std::string& path) const;
    [[nodiscard]] static std::optional<CowContainer> load_checkpoint_file(
        const std::string& path, Status* error = nullptr);

private:
    struct VolumeState {
        VolumeConfig config;
        std::uint64_t used_blocks = 0;
        Xid current_xid = 0;
        OmapIndex omap;
    };

    std::uint64_t total_blocks_ = 0;
    std::uint64_t block_size_ = 0;
    Spaceman spaceman_;
    std::map<std::string, VolumeState> volumes_;
    std::map<Xid, std::uint64_t> active_readers_; // xid -> reference count

    [[nodiscard]] VolumeState* find_volume(std::string_view name);
    [[nodiscard]] const VolumeState* find_volume(std::string_view name) const;
    [[nodiscard]] std::uint64_t volume_availability(
        const VolumeState& volume) const noexcept;
    [[nodiscard]] Xid compute_min_live_xid() const noexcept;
    Status refresh_watermark();
    Status reclaim_locked(VolumeState& volume);
    [[nodiscard]] bool check_checkpoint_invariants(
        std::string* reason = nullptr) const;
};

} // namespace cowfs
