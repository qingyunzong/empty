#ifndef RAID10_GEOMETRY_HPP
#define RAID10_GEOMETRY_HPP

#include <cstdint>
#include <optional>
#include <vector>

namespace raid10 {

using Sector = std::uint64_t;

constexpr std::uint32_t kSectorBytes = 512;

enum class Layout {
    Near,
    Far,
    Offset,
};

const char* layout_name(Layout layout);

struct ChunkReplica {
    std::uint32_t disk = 0;
    Sector chunk = 0;
};

struct Replica {
    std::uint32_t disk = 0;
    Sector sector = 0;
};

/*
 * RAID10 geometry following the Linux md RAID10 definitions.
 *
 * A member disk is described by its usable size in 512-byte sectors.  The
 * logical volume size is derived with the same rounding rules as md:
 *
 *   member_chunks = floor(member_sectors / chunk_sectors)
 *   logical_chunks = floor(floor(member_chunks / far_copies) * disks /
 *                          near_copies)
 *
 * Layout parameters:
 *   near   : near_copies = copies, far_copies = 1, far_offset = false
 *   far    : near_copies = 1,      far_copies = copies, far_offset = false
 *   offset : near_copies = 1,      far_copies = copies, far_offset = true
 *
 * For "far" the distance between copies is
 *   stride = floor(used_chunks_per_member / far_copies) * chunk_sectors.
 * For "offset" the distance is exactly one chunk (one "stripe" in md's
 * raid10 terminology).
 */
class Geometry {
public:
    Geometry(Layout layout,
             unsigned disks,
             unsigned copies,
             unsigned chunk_sectors,
             Sector member_sectors);

    Layout layout() const { return layout_; }
    unsigned disks() const { return disks_; }
    unsigned copies() const { return copies_; }
    unsigned near_copies() const { return near_copies_; }
    unsigned far_copies() const { return far_copies_; }
    bool far_offset() const { return far_offset_; }

    unsigned chunk_sectors() const { return chunk_sectors_; }
    unsigned chunk_shift() const { return chunk_shift_; }

    Sector member_sectors() const { return member_sectors_; }
    Sector member_chunks() const { return member_chunks_; }
    Sector member_used_chunks() const { return member_used_chunks_; }
    Sector member_used_sectors() const { return member_used_sectors_; }

    Sector logical_chunks() const { return logical_chunks_; }
    Sector logical_sectors() const { return logical_sectors_; }

    Sector stride_chunks() const { return stride_chunks_; }
    Sector stride_sectors() const { return stride_chunks_ * chunk_sectors_; }

    /* All K replicas of a logical sector, in md slot order. */
    std::vector<Replica> map(Sector logical_sector) const;

    /* One replica of a logical sector.  replica must be < copies(). */
    Replica map_copy(Sector logical_sector, unsigned replica) const;

    /* Chunk level mapping used by the I/O and rebuild paths. */
    std::vector<ChunkReplica> map_chunk(Sector logical_chunk) const;

    /*
     * Inverse mapping.  Returns the logical sector backed by
     * (disk, physical_sector), or nullopt when that location is not used by
     * this geometry.  A physical location belongs to exactly one replica of
     * exactly one logical sector.
     */
    std::optional<Sector> inverse(std::uint32_t disk,
                                  Sector physical_sector) const;

    /* Convenience alias for the physical -> logical direction. */
    std::optional<Sector> map_physical(std::uint32_t disk,
                                       Sector physical_sector) const {
        return inverse(disk, physical_sector);
    }

    /* Index of the replica on disk for a logical chunk, or nullopt. */
    std::optional<unsigned> replica_on_disk(Sector logical_chunk,
                                            std::uint32_t disk) const;

    bool contains_logical(Sector logical_sector, Sector sectors) const;

private:
    unsigned advance_far(unsigned disk, unsigned step) const;

    Layout layout_;
    unsigned disks_;
    unsigned copies_;
    unsigned near_copies_;
    unsigned far_copies_;
    bool far_offset_;
    unsigned chunk_sectors_;
    unsigned chunk_shift_;
    Sector member_sectors_;
    Sector member_chunks_;
    Sector member_used_chunks_;
    Sector member_used_sectors_;
    Sector logical_chunks_;
    Sector logical_sectors_;
    Sector stride_chunks_;
};

}  // namespace raid10

#endif  // RAID10_GEOMETRY_HPP
