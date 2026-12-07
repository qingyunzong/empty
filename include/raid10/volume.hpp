#ifndef RAID10_VOLUME_HPP
#define RAID10_VOLUME_HPP

#include "raid10/geometry.hpp"

#include <cstdint>
#include <mutex>
#include <utility>
#include <vector>

namespace raid10 {

struct RecoveryStats {
    Sector chunks_total = 0;
    Sector chunks_scanned = 0;
    Sector chunks_rebuilt = 0;
    Sector chunks_skipped = 0;
    Sector chunks_unrecoverable = 0;
};

struct ResyncStats {
    Sector chunks_total = 0;
    Sector chunks_scanned = 0;
    Sector chunks_mismatched = 0;
    Sector copies_repaired = 0;
    Sector chunks_unrecoverable = 0;
};

/*
 * In-memory RAID10 volume with the three md layouts.
 *
 * Each member is a byte array of 512-byte sectors.  A member can be online or
 * failed, can carry local bad-sector ranges, and has a simulated head
 * position used for degraded-read selection.  Writes fan out to every healthy
 * replica.  Reads choose the healthy replica with the smallest head distance.
 *
 * Recovery and resync are incremental, chunk-at-a-time state machines.  The
 * volume lock serialises I/O with each maintenance step, and a per-logical-
 * chunk write generation prevents a stale copy from being written back over
 * a concurrent write.
 */
class Volume {
public:
    Volume(Layout layout,
           unsigned disks,
           unsigned copies,
           unsigned chunk_sectors,
           Sector member_sectors);
    explicit Volume(Geometry geometry);

    const Geometry& geometry() const { return geometry_; }
    unsigned disks() const { return geometry_.disks(); }
    unsigned copies() const { return geometry_.copies(); }
    Sector logical_sectors() const { return geometry_.logical_sectors(); }

    bool read(Sector logical_sector, void* buffer, Sector sectors);
    bool write(Sector logical_sector, const void* buffer, Sector sectors);

    void set_online(std::uint32_t disk, bool online);
    bool online(std::uint32_t disk) const;

    /* Mark a member failed.  Its data is left in place but becomes unreadable. */
    void fail(std::uint32_t disk);

    /*
     * Install a replacement/hot spare.  The member becomes online with a
     * blank data area; every logical chunk replica on it is marked invalid
     * and must be filled by recovery.
     */
    void replace(std::uint32_t disk);

    void mark_bad_sector(std::uint32_t disk, Sector start, Sector sectors);
    void clear_bad_sectors(std::uint32_t disk);
    bool is_bad(std::uint32_t disk, Sector start, Sector sectors) const;

    void set_head(std::uint32_t disk, Sector sector);
    Sector head(std::uint32_t disk) const;

    /*
     * Recovery: rebuild every invalid replica of 'disk' from a healthy copy.
     * recovery_step() processes at most max_chunks logical chunks and returns
     * true when the whole scan is finished.
     */
    bool begin_recovery(std::uint32_t disk);
    bool recovery_active() const;
    bool recovery_step(Sector max_chunks);
    void run_recovery();
    Sector recovery_remaining() const;
    RecoveryStats recovery_stats() const;

    /*
     * Resync: scan all stripes, compare every usable replica, repair silent
     * mismatches and fill invalid copies.  A two-copy tie is resolved in
     * favour of the lower md slot (the first replica in map order).
     */
    bool begin_resync();
    bool resync_active() const;
    bool resync_step(Sector max_chunks);
    void run_resync();
    ResyncStats resync_stats() const;

    bool maintenance_active() const;

    /* Last-operation observability, mainly for tests and diagnostics. */
    const std::vector<std::uint32_t>& last_read_disks() const;
    const std::vector<std::uint32_t>& last_write_disks() const;
    bool last_operation_degraded() const;

    /*
     * Direct member access for fault injection and verification.  These are
     * not serialised with concurrent I/O.
     */
    const std::uint8_t* member_sector(std::uint32_t disk, Sector sector) const;
    std::uint8_t* member_sector(std::uint32_t disk, Sector sector);

    bool member_chunk_valid(std::uint32_t disk, Sector logical_chunk) const;

private:
    struct BadRange {
        Sector begin;
        Sector end;
    };

    struct Member {
        bool online = true;
        Sector head = 0;
        std::vector<std::uint8_t> data;
        std::vector<std::uint8_t> valid;  // one flag per logical chunk
        std::vector<BadRange> bad;        // sorted, disjoint [begin,end)
    };

    enum class Maintenance {
        None,
        Recovery,
        Resync,
    };

    static Sector distance(Sector a, Sector b);

    Sector good_run(std::uint32_t disk, Sector start, Sector limit) const;
    bool chunk_completely_good(std::uint32_t disk, Sector logical_chunk) const;
    std::uint8_t* mutable_chunk_ptr(std::uint32_t disk, Sector physical_chunk);
    const std::uint8_t* chunk_ptr(std::uint32_t disk,
                                  Sector physical_chunk) const;
    void invalidate_member(std::uint32_t disk);
    std::vector<std::uint32_t> usable_replicas(Sector logical_chunk,
                                               bool require_valid) const;

    Geometry geometry_;
    std::vector<Member> members_;
    std::vector<Sector> write_generation_;
    std::vector<std::uint64_t> chunk_digest_;

    mutable std::mutex mutex_;
    Maintenance maintenance_ = Maintenance::None;
    std::uint32_t recovery_target_ = 0;
    Sector scan_cursor_ = 0;
    RecoveryStats recovery_stats_;
    ResyncStats resync_stats_;

    std::vector<std::uint32_t> last_read_disks_;
    std::vector<std::uint32_t> last_write_disks_;
    bool last_operation_degraded_ = false;
};

}  // namespace raid10

#endif  // RAID10_VOLUME_HPP
