#include "raid10/geometry.hpp"

#include <cassert>
#include <limits>
#include <stdexcept>

namespace raid10 {

namespace {

bool is_power_of_two(unsigned value) {
    return value != 0 && (value & (value - 1)) == 0;
}

unsigned floor_log2(unsigned value) {
    unsigned shift = 0;
    while (value > 1) {
        value >>= 1;
        ++shift;
    }
    return shift;
}

Sector ceil_div_sector(Sector a, Sector b) {
    return (a + b - 1) / b;
}

}  // namespace

const char* layout_name(Layout layout) {
    switch (layout) {
        case Layout::Near:
            return "near";
        case Layout::Far:
            return "far";
        case Layout::Offset:
            return "offset";
    }
    return "unknown";
}

Geometry::Geometry(Layout layout,
                   unsigned disks,
                   unsigned copies,
                   unsigned chunk_sectors,
                   Sector member_sectors)
    : layout_(layout),
      disks_(disks),
      copies_(copies),
      near_copies_(1),
      far_copies_(1),
      far_offset_(false),
      chunk_sectors_(chunk_sectors),
      chunk_shift_(0),
      member_sectors_(member_sectors),
      member_chunks_(0),
      member_used_chunks_(0),
      member_used_sectors_(0),
      logical_chunks_(0),
      logical_sectors_(0),
      stride_chunks_(0) {
    if (disks_ < 2) {
        throw std::invalid_argument("RAID10 requires at least two member disks");
    }
    if (copies_ < 2 || copies_ > disks_) {
        throw std::invalid_argument("copies must satisfy 2 <= K <= N");
    }
    if (!is_power_of_two(chunk_sectors_)) {
        throw std::invalid_argument("chunk_sectors must be a power of two");
    }
    if (chunk_sectors_ > (1u << 30)) {
        throw std::invalid_argument("chunk_sectors is unreasonably large");
    }
    if (member_sectors == 0) {
        throw std::invalid_argument("member_sectors must be non-zero");
    }

    switch (layout_) {
        case Layout::Near:
            near_copies_ = copies_;
            far_copies_ = 1;
            far_offset_ = false;
            break;
        case Layout::Far:
            near_copies_ = 1;
            far_copies_ = copies_;
            far_offset_ = false;
            break;
        case Layout::Offset:
            near_copies_ = 1;
            far_copies_ = copies_;
            far_offset_ = true;
            break;
    }

    chunk_shift_ = floor_log2(chunk_sectors_);
    member_chunks_ = member_sectors / chunk_sectors_;
    if (member_chunks_ == 0) {
        throw std::invalid_argument("member_sectors is smaller than one chunk");
    }

    /*
     * md's raid10_size(): split the member into far regions, spread the
     * regions over the member disks, then remove the near-copy factor.
     * The two floors are applied in this order in the kernel.
     */
    Sector region_chunks = member_chunks_ / far_copies_;
    if (region_chunks == 0) {
        throw std::invalid_argument("member is too small for the far copy count");
    }
    if (region_chunks > std::numeric_limits<Sector>::max() / disks_) {
        throw std::invalid_argument("member size overflows the sector domain");
    }
    logical_chunks_ = (region_chunks * disks_) / near_copies_;
    if (logical_chunks_ == 0) {
        throw std::invalid_argument("logical volume would be empty");
    }

    /*
     * md's calc_sectors(): rounded number of physical chunks used on each
     * member.  ceil(logical_chunks * copies / disks).
     */
    if (logical_chunks_ > std::numeric_limits<Sector>::max() / copies_) {
        throw std::invalid_argument("logical chunk count overflows");
    }
    const Sector scaled = logical_chunks_ * copies_;
    member_used_chunks_ = ceil_div_sector(scaled, disks_);
    if (member_used_chunks_ > member_chunks_) {
        throw std::invalid_argument("logical geometry exceeds member capacity");
    }
    member_used_sectors_ = member_used_chunks_ * chunk_sectors_;
    logical_sectors_ = logical_chunks_ * chunk_sectors_;

    if (far_offset_) {
        stride_chunks_ = 1;
    } else {
        stride_chunks_ = member_used_chunks_ / far_copies_;
        if (stride_chunks_ == 0) {
            throw std::invalid_argument("member is too small for the far stride");
        }
    }
}

unsigned Geometry::advance_far(unsigned disk, unsigned step) const {
    /*
     * Legacy md far geometry uses the whole disk set as one far set:
     * (disk + near_copies) modulo raid_disks.  Keeping this explicit makes
     * the odd-member-disk cyclic wrap identical to the kernel formula for
     * the layouts implemented here.
     */
    const unsigned next = disk + step;
    return next % disks_;
}

std::vector<ChunkReplica> Geometry::map_chunk(Sector logical_chunk) const {
    if (logical_chunk >= logical_chunks_) {
        throw std::out_of_range("logical chunk outside the volume");
    }

    std::vector<ChunkReplica> result;
    result.reserve(copies_);

    /*
     * md __raid10_find_phys():
     *   stripe = chunk * near_copies
     *   dev    = stripe % raid_disks
     *   row    = stripe / raid_disks
     *   if far_offset: row *= far_copies
     *
     * Near copies advance the disk by one and, on crossing disk N, advance
     * the physical row by one.  Far copies keep the near-copy row and add
     * stride per replica, advancing the disk by near_copies (modulo N).
     */
    const Sector stripe = logical_chunk * near_copies_;
    unsigned disk = static_cast<unsigned>(stripe % disks_);
    Sector row = stripe / disks_;
    if (far_offset_) {
        row *= far_copies_;
    }

    unsigned outer_disk = disk;
    Sector outer_row = row;

    for (unsigned n = 0; n < near_copies_; ++n) {
        unsigned replica_disk = outer_disk;
        const Sector replica_row = outer_row;

        result.push_back(ChunkReplica{replica_disk, replica_row});
        for (unsigned f = 1; f < far_copies_; ++f) {
            replica_disk = advance_far(replica_disk, near_copies_);
            result.push_back(
                ChunkReplica{replica_disk, replica_row + f * stride_chunks_});
        }

        ++outer_disk;
        if (outer_disk == disks_) {
            outer_disk = 0;
            ++outer_row;
        }
    }

    assert(result.size() == copies_);
    return result;
}

std::vector<Replica> Geometry::map(Sector logical_sector) const {
    if (logical_sector >= logical_sectors_) {
        throw std::out_of_range("logical sector outside the volume");
    }

    const Sector chunk = logical_sector / chunk_sectors_;
    const Sector offset = logical_sector % chunk_sectors_;
    const std::vector<ChunkReplica> chunk_map = map_chunk(chunk);

    std::vector<Replica> result;
    result.reserve(chunk_map.size());
    for (const ChunkReplica& entry : chunk_map) {
        result.push_back(Replica{
            entry.disk,
            entry.chunk * chunk_sectors_ + offset,
        });
    }
    return result;
}

Replica Geometry::map_copy(Sector logical_sector, unsigned replica) const {
    if (replica >= copies_) {
        throw std::out_of_range("replica index outside the copy count");
    }
    std::vector<ChunkReplica> chunk_map = map_chunk(
        logical_sector / chunk_sectors_);
    return Replica{
        chunk_map[replica].disk,
        chunk_map[replica].chunk * chunk_sectors_ +
            (logical_sector % chunk_sectors_),
    };
}

std::optional<Sector> Geometry::inverse(std::uint32_t disk,
                                        Sector physical_sector) const {
    if (disk >= disks_ || physical_sector >= member_used_sectors_) {
        return std::nullopt;
    }

    const Sector physical_chunk = physical_sector / chunk_sectors_;
    const Sector offset = physical_sector % chunk_sectors_;

    /*
     * Invert the per-copy construction.  There are only
     * near_copies * far_copies candidates, so an exact algebraic candidate
     * search followed by a forward verification is cheaper and safer than
     * inverting the modular far-set wrap by hand.
     */
    for (unsigned n = 0; n < near_copies_; ++n) {
        for (unsigned f = 0; f < far_copies_; ++f) {
            const Sector far_rows = f * stride_chunks_;
            if (physical_chunk < far_rows) {
                continue;
            }
            const Sector outer_chunk = physical_chunk - far_rows;

            /* Undo the far-disk advance for this slot. */
            const unsigned inner_disk =
                static_cast<unsigned>((disk + disks_ -
                                       (f * near_copies_) % disks_) % disks_);
            /* Undo the near-disk advance and the possible row wrap. */
            const unsigned unwrapped =
                (inner_disk + disks_ - (n % disks_)) % disks_;
            const unsigned wrapped = (unwrapped + n) / disks_;
            if (outer_chunk < wrapped) {
                continue;
            }
            const Sector base_row = outer_chunk - wrapped;

            Sector stripe_row = base_row;
            if (far_offset_) {
                if (base_row % far_copies_ != 0) {
                    continue;
                }
                stripe_row = base_row / far_copies_;
            }

            const Sector stripe = stripe_row * disks_ + unwrapped;
            if (stripe % near_copies_ != 0) {
                continue;
            }
            const Sector logical_chunk = stripe / near_copies_;
            if (logical_chunk >= logical_chunks_) {
                continue;
            }

            /* Reject false arithmetic candidates. */
            bool matched = false;
            for (const ChunkReplica& entry : map_chunk(logical_chunk)) {
                if (entry.disk == disk && entry.chunk == physical_chunk) {
                    matched = true;
                    break;
                }
            }
            if (matched) {
                return logical_chunk * chunk_sectors_ + offset;
            }
        }
    }
    return std::nullopt;
}

std::optional<unsigned> Geometry::replica_on_disk(Sector logical_chunk,
                                                  std::uint32_t disk) const {
    if (logical_chunk >= logical_chunks_ || disk >= disks_) {
        return std::nullopt;
    }
    const std::vector<ChunkReplica> chunk_map = map_chunk(logical_chunk);
    for (unsigned i = 0; i < chunk_map.size(); ++i) {
        if (chunk_map[i].disk == disk) {
            return i;
        }
    }
    return std::nullopt;
}

bool Geometry::contains_logical(Sector logical_sector, Sector sectors) const {
    if (logical_sector > logical_sectors_) {
        return false;
    }
    return sectors <= logical_sectors_ - logical_sector;
}

}  // namespace raid10
