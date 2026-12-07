#include "raid10/volume.hpp"

#include <algorithm>
#include <cstring>
#include <limits>
#include <stdexcept>

namespace raid10 {

namespace {

Sector saturating_add(Sector a, Sector b) {
    if (a > std::numeric_limits<Sector>::max() - b) {
        return std::numeric_limits<Sector>::max();
    }
    return a + b;
}

std::uint64_t digest_bytes(const std::uint8_t* data, std::size_t bytes) {
    /* FNV-1a; used only to identify which replica agrees with the last write. */
    std::uint64_t hash = 1469598103934665603ULL;
    for (std::size_t i = 0; i < bytes; ++i) {
        hash ^= data[i];
        hash *= 1099511628211ULL;
    }
    return hash;
}

}  // namespace

Sector Volume::distance(Sector a, Sector b) {
    return a >= b ? a - b : b - a;
}

Volume::Volume(Layout layout,
               unsigned disks,
               unsigned copies,
               unsigned chunk_sectors,
               Sector member_sectors)
    : Volume(Geometry(layout, disks, copies, chunk_sectors, member_sectors)) {}

Volume::Volume(Geometry geometry)
    : geometry_(std::move(geometry)),
      members_(geometry_.disks()),
      write_generation_(geometry_.logical_chunks(), 0),
      chunk_digest_(geometry_.logical_chunks(), 0) {
    if (geometry_.member_sectors() >
        std::numeric_limits<std::size_t>::max() / kSectorBytes) {
        throw std::invalid_argument("member size overflows address space");
    }
    const std::size_t bytes_per_member =
        static_cast<std::size_t>(geometry_.member_sectors()) * kSectorBytes;
    for (Member& member : members_) {
        member.data.assign(bytes_per_member, 0);
        member.valid.assign(geometry_.logical_chunks(), 1);
        member.head = 0;
        member.online = true;
    }

    /*
     * Initial members are zero-filled, so every logical chunk has the same
     * digest until the first write.
     */
    const std::size_t chunk_bytes =
        static_cast<std::size_t>(geometry_.chunk_sectors()) * kSectorBytes;
    std::vector<std::uint8_t> zeros(chunk_bytes, 0);
    const std::uint64_t zero_digest = digest_bytes(zeros.data(), zeros.size());
    std::fill(chunk_digest_.begin(), chunk_digest_.end(), zero_digest);
}

Sector Volume::good_run(std::uint32_t disk, Sector start, Sector limit) const {
    if (disk >= members_.size() || limit == 0) {
        return 0;
    }
    const Member& member = members_[disk];
    const Sector end = start + limit;

    for (const BadRange& range : member.bad) {
        if (range.end <= start) {
            continue;
        }
        if (range.begin >= end) {
            break;
        }
        if (range.begin <= start) {
            return 0;
        }
        return range.begin - start;
    }
    return limit;
}

bool Volume::chunk_completely_good(std::uint32_t disk,
                                   Sector logical_chunk) const {
    if (disk >= members_.size() || logical_chunk >= geometry_.logical_chunks()) {
        return false;
    }
    const auto replica = geometry_.replica_on_disk(logical_chunk, disk);
    if (!replica.has_value()) {
        return false;
    }
    const Sector chunk_start = geometry_.map_chunk(logical_chunk)[*replica].chunk *
                               geometry_.chunk_sectors();
    return good_run(disk, chunk_start, geometry_.chunk_sectors()) ==
           geometry_.chunk_sectors();
}

std::uint8_t* Volume::mutable_chunk_ptr(std::uint32_t disk,
                                        Sector physical_chunk) {
    return members_[disk].data.data() +
           static_cast<std::size_t>(physical_chunk) * geometry_.chunk_sectors() *
               kSectorBytes;
}

const std::uint8_t* Volume::chunk_ptr(std::uint32_t disk,
                                      Sector physical_chunk) const {
    return members_[disk].data.data() +
           static_cast<std::size_t>(physical_chunk) * geometry_.chunk_sectors() *
               kSectorBytes;
}

void Volume::invalidate_member(std::uint32_t disk) {
    Member& member = members_[disk];
    for (Sector chunk = 0; chunk < geometry_.logical_chunks(); ++chunk) {
        if (geometry_.replica_on_disk(chunk, disk).has_value()) {
            member.valid[chunk] = 0;
        }
    }
}

std::vector<std::uint32_t> Volume::usable_replicas(Sector logical_chunk,
                                                   bool require_valid) const {
    std::vector<std::uint32_t> result;
    const std::vector<ChunkReplica> replicas = geometry_.map_chunk(logical_chunk);
    for (unsigned i = 0; i < replicas.size(); ++i) {
        const std::uint32_t disk = replicas[i].disk;
        if (!members_[disk].online) {
            continue;
        }
        if (require_valid && !members_[disk].valid[logical_chunk]) {
            continue;
        }
        if (!chunk_completely_good(disk, logical_chunk)) {
            continue;
        }
        result.push_back(i);
    }
    return result;
}

bool Volume::read(Sector logical_sector, void* buffer, Sector sectors) {
    if (buffer == nullptr && sectors != 0) {
        return false;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    last_read_disks_.clear();
    last_operation_degraded_ = false;
    if (!geometry_.contains_logical(logical_sector, sectors)) {
        return false;
    }

    std::uint8_t* output = static_cast<std::uint8_t*>(buffer);
    Sector position = logical_sector;
    Sector remaining = sectors;

    while (remaining != 0) {
        const Sector chunk = position / geometry_.chunk_sectors();
        const Sector chunk_offset = position % geometry_.chunk_sectors();
        const Sector segment =
            std::min(remaining, geometry_.chunk_sectors() - chunk_offset);
        const std::vector<ChunkReplica> replicas = geometry_.map_chunk(chunk);

        bool any_unavailable = false;
        for (const ChunkReplica& replica : replicas) {
            const Member& member = members_[replica.disk];
            const Sector physical =
                replica.chunk * geometry_.chunk_sectors() + chunk_offset;
            if (!member.online || !member.valid[chunk] ||
                good_run(replica.disk, physical, segment) != segment) {
                any_unavailable = true;
                break;
            }
        }
        if (any_unavailable && replicas.size() > 1) {
            last_operation_degraded_ = true;
        }

        Sector served = 0;
        while (served < segment) {
            int best_index = -1;
            Sector best_distance = 0;
            Sector best_run = 0;
            Sector best_physical = 0;

            for (unsigned i = 0; i < replicas.size(); ++i) {
                const std::uint32_t disk = replicas[i].disk;
                const Member& member = members_[disk];
                if (!member.online || !member.valid[chunk]) {
                    continue;
                }
                const Sector physical =
                    replicas[i].chunk * geometry_.chunk_sectors() +
                    chunk_offset + served;
                const Sector run = good_run(disk, physical, segment - served);
                if (run == 0) {
                    continue;
                }
                const Sector dist = distance(member.head, physical);
                const bool better =
                    best_index < 0 || dist < best_distance ||
                    (dist == best_distance &&
                     (run > best_run ||
                      (run == best_run && disk < replicas[best_index].disk)));
                if (better) {
                    best_index = static_cast<int>(i);
                    best_distance = dist;
                    best_run = run;
                    best_physical = physical;
                }
            }

            if (best_index < 0) {
                /* No online, valid, locally-good replica for this byte range. */
                return false;
            }

            const std::uint32_t disk = replicas[best_index].disk;
            std::memcpy(output + static_cast<std::size_t>(served) * kSectorBytes,
                        members_[disk].data.data() +
                            static_cast<std::size_t>(best_physical) * kSectorBytes,
                        static_cast<std::size_t>(best_run) * kSectorBytes);

            members_[disk].head = saturating_add(best_physical, best_run);
            last_read_disks_.push_back(disk);
            served += best_run;
        }

        output += static_cast<std::size_t>(segment) * kSectorBytes;
        position += segment;
        remaining -= segment;
    }
    return true;
}

bool Volume::write(Sector logical_sector, const void* buffer, Sector sectors) {
    if (buffer == nullptr && sectors != 0) {
        return false;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    last_write_disks_.clear();
    last_operation_degraded_ = false;
    if (!geometry_.contains_logical(logical_sector, sectors)) {
        return false;
    }

    const std::uint8_t* input = static_cast<const std::uint8_t*>(buffer);
    Sector position = logical_sector;
    Sector remaining = sectors;

    while (remaining != 0) {
        const Sector chunk = position / geometry_.chunk_sectors();
        const Sector chunk_offset = position % geometry_.chunk_sectors();
        const Sector segment =
            std::min(remaining, geometry_.chunk_sectors() - chunk_offset);

        const std::vector<ChunkReplica> replicas = geometry_.map_chunk(chunk);
        unsigned copies_written = 0;
        std::uint32_t digest_disk = 0;
        bool have_digest_disk = false;
        const std::uint64_t prior_digest = chunk_digest_[chunk];
        const std::size_t full_chunk_bytes =
            static_cast<std::size_t>(geometry_.chunk_sectors()) * kSectorBytes;

        for (const ChunkReplica& replica : replicas) {
            Member& member = members_[replica.disk];
            if (!member.online) {
                /* This write did not reach the member; its copy is now stale. */
                member.valid[chunk] = 0;
                continue;
            }
            const Sector physical =
                replica.chunk * geometry_.chunk_sectors() + chunk_offset;
            if (good_run(replica.disk, physical, segment) != segment) {
                /* A locally-bad range makes this copy unreliable until repaired. */
                member.valid[chunk] = 0;
                continue;
            }

            /*
             * For a partial write, anchor the new digest to a replica whose
             * pre-write contents matched the previous logical digest.  That
             * keeps silent corruption from being promoted to authoritative
             * merely because it happened to sit in an early md slot.
             */
            if (!have_digest_disk &&
                digest_bytes(chunk_ptr(replica.disk, replica.chunk),
                             full_chunk_bytes) == prior_digest) {
                digest_disk = replica.disk;
                have_digest_disk = true;
            }

            std::memcpy(member.data.data() +
                            static_cast<std::size_t>(physical) * kSectorBytes,
                        input, static_cast<std::size_t>(segment) * kSectorBytes);

            if (segment == geometry_.chunk_sectors()) {
                member.valid[chunk] = 1;
            }
            last_write_disks_.push_back(replica.disk);
            if (!have_digest_disk && member.valid[chunk]) {
                digest_disk = replica.disk;
                have_digest_disk = true;
            }
            ++copies_written;
        }

        if (copies_written == 0) {
            return false;
        }
        if (copies_written != replicas.size()) {
            last_operation_degraded_ = true;
        }

        if (segment == geometry_.chunk_sectors()) {
            chunk_digest_[chunk] =
                digest_bytes(input, static_cast<std::size_t>(segment) *
                                         kSectorBytes);
        } else if (have_digest_disk) {
            const std::uint32_t reference_disk = digest_disk;
            const auto reference_replica =
                geometry_.replica_on_disk(chunk, reference_disk);
            if (reference_replica.has_value()) {
                const std::uint8_t* begin =
                    chunk_ptr(reference_disk, replicas[*reference_replica].chunk);
                chunk_digest_[chunk] =
                    digest_bytes(begin, static_cast<std::size_t>(
                                                geometry_.chunk_sectors()) *
                                            kSectorBytes);
            }
        }

        ++write_generation_[chunk];
        input += static_cast<std::size_t>(segment) * kSectorBytes;
        position += segment;
        remaining -= segment;
    }
    return true;
}

void Volume::set_online(std::uint32_t disk, bool online) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (disk >= members_.size()) {
        throw std::out_of_range("member disk outside the array");
    }
    members_[disk].online = online;
}

bool Volume::online(std::uint32_t disk) const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (disk >= members_.size()) {
        throw std::out_of_range("member disk outside the array");
    }
    return members_[disk].online;
}

void Volume::fail(std::uint32_t disk) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (disk >= members_.size()) {
        throw std::out_of_range("member disk outside the array");
    }
    members_[disk].online = false;
}

void Volume::replace(std::uint32_t disk) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (disk >= members_.size()) {
        throw std::out_of_range("member disk outside the array");
    }
    Member& member = members_[disk];
    std::fill(member.data.begin(), member.data.end(), 0);
    member.bad.clear();
    member.head = 0;
    member.online = true;
    invalidate_member(disk);
}

void Volume::mark_bad_sector(std::uint32_t disk, Sector start, Sector sectors) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (disk >= members_.size()) {
        throw std::out_of_range("member disk outside the array");
    }
    if (sectors == 0) {
        return;
    }
    const Sector limit = geometry_.member_sectors();
    if (start >= limit) {
        return;
    }
    const Sector end = std::min(limit, saturating_add(start, sectors));

    auto& ranges = members_[disk].bad;
    BadRange fresh{start, end};
    std::vector<BadRange> merged;
    merged.reserve(ranges.size() + 1);
    bool inserted = false;
    for (const BadRange& range : ranges) {
        if (range.end < fresh.begin) {
            merged.push_back(range);
        } else if (range.begin > fresh.end) {
            if (!inserted) {
                merged.push_back(fresh);
                inserted = true;
            }
            merged.push_back(range);
        } else {
            fresh.begin = std::min(fresh.begin, range.begin);
            fresh.end = std::max(fresh.end, range.end);
        }
    }
    if (!inserted) {
        merged.push_back(fresh);
    }
    ranges.swap(merged);
}

void Volume::clear_bad_sectors(std::uint32_t disk) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (disk >= members_.size()) {
        throw std::out_of_range("member disk outside the array");
    }
    members_[disk].bad.clear();
}

bool Volume::is_bad(std::uint32_t disk, Sector start, Sector sectors) const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (disk >= members_.size()) {
        throw std::out_of_range("member disk outside the array");
    }
    return sectors != 0 && good_run(disk, start, sectors) != sectors;
}

void Volume::set_head(std::uint32_t disk, Sector sector) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (disk >= members_.size()) {
        throw std::out_of_range("member disk outside the array");
    }
    members_[disk].head = sector;
}

Sector Volume::head(std::uint32_t disk) const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (disk >= members_.size()) {
        throw std::out_of_range("member disk outside the array");
    }
    return members_[disk].head;
}

bool Volume::begin_recovery(std::uint32_t disk) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (disk >= members_.size()) {
        throw std::out_of_range("member disk outside the array");
    }
    if (!members_[disk].online || maintenance_ != Maintenance::None) {
        return false;
    }
    maintenance_ = Maintenance::Recovery;
    recovery_target_ = disk;
    scan_cursor_ = 0;
    recovery_stats_ = RecoveryStats{};
    recovery_stats_.chunks_total = geometry_.logical_chunks();
    return true;
}

bool Volume::recovery_active() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return maintenance_ == Maintenance::Recovery;
}

bool Volume::recovery_step(Sector max_chunks) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (maintenance_ != Maintenance::Recovery) {
        return true;
    }

    const std::uint32_t target = recovery_target_;
    Member& target_member = members_[target];
    std::vector<std::uint8_t> buffer(
        static_cast<std::size_t>(geometry_.chunk_sectors()) * kSectorBytes);

    Sector processed = 0;
    while (processed < max_chunks &&
           scan_cursor_ < geometry_.logical_chunks()) {
        const Sector chunk = scan_cursor_++;
        ++recovery_stats_.chunks_scanned;
        ++processed;

        if (!geometry_.replica_on_disk(chunk, target).has_value()) {
            ++recovery_stats_.chunks_skipped;
            continue;
        }
        if (target_member.valid[chunk] != 0) {
            ++recovery_stats_.chunks_skipped;
            continue;
        }
        if (!target_member.online) {
            ++recovery_stats_.chunks_unrecoverable;
            continue;
        }
        if (!chunk_completely_good(target, chunk)) {
            ++recovery_stats_.chunks_unrecoverable;
            continue;
        }

        const std::vector<ChunkReplica> replicas = geometry_.map_chunk(chunk);
        int source_index = -1;
        Sector source_distance = 0;
        Sector source_chunk = 0;
        for (unsigned i = 0; i < replicas.size(); ++i) {
            const std::uint32_t disk = replicas[i].disk;
            if (disk == target) {
                continue;
            }
            const Member& member = members_[disk];
            if (!member.online || !member.valid[chunk] ||
                !chunk_completely_good(disk, chunk)) {
                continue;
            }
            const Sector dist =
                distance(member.head,
                         replicas[i].chunk * geometry_.chunk_sectors());
            if (source_index < 0 || dist < source_distance ||
                (dist == source_distance && disk < replicas[source_index].disk)) {
                source_index = static_cast<int>(i);
                source_distance = dist;
                source_chunk = replicas[i].chunk;
            }
        }

        if (source_index < 0) {
            ++recovery_stats_.chunks_unrecoverable;
            continue;
        }

        const std::uint32_t source_disk = replicas[source_index].disk;
        const Sector generation = write_generation_[chunk];
        std::memcpy(buffer.data(), chunk_ptr(source_disk, source_chunk), buffer.size());

        /*
         * The volume lock already excludes a concurrent writer for the whole
         * copy window.  The generation check documents and preserves the
         * invariant if the locking granularity is ever relaxed.
         */
        if (generation != write_generation_[chunk]) {
            continue;
        }

        const auto target_replica = geometry_.replica_on_disk(chunk, target);
        if (!target_replica.has_value()) {
            ++recovery_stats_.chunks_unrecoverable;
            continue;
        }
        const Sector target_chunk = replicas[*target_replica].chunk;
        std::memcpy(mutable_chunk_ptr(target, target_chunk), buffer.data(),
                    buffer.size());
        target_member.valid[chunk] = 1;
        target_member.head = saturating_add(
            target_chunk * geometry_.chunk_sectors(), geometry_.chunk_sectors());
        members_[source_disk].head = saturating_add(
            source_chunk * geometry_.chunk_sectors(), geometry_.chunk_sectors());
        ++recovery_stats_.chunks_rebuilt;
    }

    if (scan_cursor_ >= geometry_.logical_chunks()) {
        maintenance_ = Maintenance::None;
    }
    return maintenance_ != Maintenance::Recovery;
}

void Volume::run_recovery() {
    while (!recovery_step(64)) {
    }
}

Sector Volume::recovery_remaining() const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (maintenance_ != Maintenance::Recovery) {
        return 0;
    }
    return geometry_.logical_chunks() - scan_cursor_;
}

RecoveryStats Volume::recovery_stats() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return recovery_stats_;
}

bool Volume::begin_resync() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (maintenance_ != Maintenance::None) {
        return false;
    }
    maintenance_ = Maintenance::Resync;
    scan_cursor_ = 0;
    resync_stats_ = ResyncStats{};
    resync_stats_.chunks_total = geometry_.logical_chunks();
    return true;
}

bool Volume::resync_active() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return maintenance_ == Maintenance::Resync;
}

bool Volume::resync_step(Sector max_chunks) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (maintenance_ != Maintenance::Resync) {
        return true;
    }

    const Sector chunk_sectors = geometry_.chunk_sectors();
    const std::size_t chunk_bytes =
        static_cast<std::size_t>(chunk_sectors) * kSectorBytes;
    Sector processed = 0;

    while (processed < max_chunks &&
           scan_cursor_ < geometry_.logical_chunks()) {
        const Sector chunk = scan_cursor_++;
        ++resync_stats_.chunks_scanned;
        ++processed;
        const Sector generation = write_generation_[chunk];

        const std::vector<ChunkReplica> replicas = geometry_.map_chunk(chunk);
        const std::vector<std::uint32_t> usable =
            usable_replicas(chunk, /*require_valid=*/true);

        if (usable.empty()) {
            ++resync_stats_.chunks_unrecoverable;
            continue;
        }

        /* A copy on an offline or locally-bad member cannot be repaired. */
        std::vector<unsigned> repairable_invalid;
        for (unsigned i = 0; i < replicas.size(); ++i) {
            const std::uint32_t disk = replicas[i].disk;
            if (std::find(usable.begin(), usable.end(), i) != usable.end()) {
                continue;
            }
            if (members_[disk].online && chunk_completely_good(disk, chunk)) {
                repairable_invalid.push_back(i);
            }
        }

        if (usable.size() == 1) {
            /* Only one surviving copy: propagate it to every repairable slot. */
            const unsigned source_index = usable.front();
            const std::vector<std::uint8_t> source(
                chunk_ptr(replicas[source_index].disk, replicas[source_index].chunk),
                chunk_ptr(replicas[source_index].disk,
                          replicas[source_index].chunk) +
                    chunk_bytes);
            if (generation != write_generation_[chunk]) {
                continue;
            }
            for (unsigned index : repairable_invalid) {
                std::memcpy(
                    mutable_chunk_ptr(replicas[index].disk, replicas[index].chunk),
                    source.data(), chunk_bytes);
                members_[replicas[index].disk].valid[chunk] = 1;
                ++resync_stats_.copies_repaired;
            }
            chunk_digest_[chunk] =
                digest_bytes(source.data(), source.size());
            continue;
        }

        /*
         * Load each usable image.  Prefer the copy matching the digest of the
         * last successful write: this identifies the authoritative copy even
         * for two-copy layouts.  If that metadata is unavailable or also
         * stale, fall back to a per-byte majority vote with md-slot order as
         * the tie-breaker.
         */
        std::vector<std::vector<std::uint8_t>> images;
        images.reserve(usable.size());
        for (unsigned index : usable) {
            const std::uint8_t* begin =
                chunk_ptr(replicas[index].disk, replicas[index].chunk);
            images.emplace_back(begin, begin + chunk_bytes);
        }

        const std::uint64_t expected_digest = chunk_digest_[chunk];
        int digest_match = -1;
        for (unsigned i = 0; i < images.size(); ++i) {
            if (digest_bytes(images[i].data(), images[i].size()) ==
                expected_digest) {
                digest_match = static_cast<int>(i);
                break;
            }
        }

        std::vector<std::uint8_t> canonical(chunk_bytes, 0);
        bool mismatch = false;
        if (digest_match >= 0) {
            canonical = images[static_cast<std::size_t>(digest_match)];
            for (const auto& image : images) {
                if (image != canonical) {
                    mismatch = true;
                    break;
                }
            }
        } else {
            for (std::size_t byte = 0; byte < chunk_bytes; ++byte) {
                unsigned counts[256] = {0};
                for (const auto& image : images) {
                    ++counts[image[byte]];
                }
                const unsigned preferred = images.front()[byte];
                unsigned best_value = preferred;
                unsigned best_count = counts[preferred];
                for (unsigned value = 0; value < 256; ++value) {
                    if (counts[value] > best_count) {
                        best_count = counts[value];
                        best_value = value;
                    }
                }
                canonical[byte] = static_cast<std::uint8_t>(best_value);
                if (best_count != images.size()) {
                    mismatch = true;
                }
            }
        }

        if (mismatch) {
            ++resync_stats_.chunks_mismatched;
        }

        if (generation != write_generation_[chunk]) {
            continue;
        }
        bool repaired = false;
        for (unsigned i = 0; i < usable.size(); ++i) {
            const unsigned index = usable[i];
            if (images[i] == canonical) {
                continue;
            }
            std::memcpy(mutable_chunk_ptr(replicas[index].disk,
                                          replicas[index].chunk),
                        canonical.data(), chunk_bytes);
            ++resync_stats_.copies_repaired;
            repaired = true;
        }
        for (unsigned index : repairable_invalid) {
            std::memcpy(mutable_chunk_ptr(replicas[index].disk,
                                         replicas[index].chunk),
                        canonical.data(), chunk_bytes);
            members_[replicas[index].disk].valid[chunk] = 1;
            ++resync_stats_.copies_repaired;
            repaired = true;
        }

        if (repaired) {
            chunk_digest_[chunk] =
                digest_bytes(canonical.data(), canonical.size());
        }
    }

    if (scan_cursor_ >= geometry_.logical_chunks()) {
        maintenance_ = Maintenance::None;
    }
    return maintenance_ != Maintenance::Resync;
}

void Volume::run_resync() {
    while (!resync_step(64)) {
    }
}

ResyncStats Volume::resync_stats() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return resync_stats_;
}

bool Volume::maintenance_active() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return maintenance_ != Maintenance::None;
}

const std::vector<std::uint32_t>& Volume::last_read_disks() const {
    return last_read_disks_;
}

const std::vector<std::uint32_t>& Volume::last_write_disks() const {
    return last_write_disks_;
}

bool Volume::last_operation_degraded() const {
    return last_operation_degraded_;
}

const std::uint8_t* Volume::member_sector(std::uint32_t disk,
                                          Sector sector) const {
    if (disk >= members_.size() || sector >= geometry_.member_sectors()) {
        return nullptr;
    }
    return members_[disk].data.data() +
           static_cast<std::size_t>(sector) * kSectorBytes;
}

std::uint8_t* Volume::member_sector(std::uint32_t disk, Sector sector) {
    if (disk >= members_.size() || sector >= geometry_.member_sectors()) {
        return nullptr;
    }
    return members_[disk].data.data() +
           static_cast<std::size_t>(sector) * kSectorBytes;
}

bool Volume::member_chunk_valid(std::uint32_t disk, Sector logical_chunk) const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (disk >= members_.size() || logical_chunk >= geometry_.logical_chunks()) {
        return false;
    }
    return members_[disk].valid[logical_chunk] != 0;
}

}  // namespace raid10
