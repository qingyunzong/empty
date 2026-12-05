#include "cowfs/omap_spaceman.hpp"

#include <algorithm>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <limits>
#include <stdexcept>
#include <utility>

namespace cowfs {

std::string_view status_name(Status status) noexcept {
    switch (status) {
    case Status::ok:
        return "ok";
    case Status::invalid_argument:
        return "invalid argument";
    case Status::invalid_xid:
        return "invalid xid";
    case Status::invalid_watermark:
        return "invalid watermark";
    case Status::duplicate_key:
        return "duplicate key";
    case Status::duplicate_snapshot:
        return "duplicate snapshot";
    case Status::snapshot_not_found:
        return "snapshot not found";
    case Status::volume_already_exists:
        return "volume already exists";
    case Status::volume_not_found:
        return "volume not found";
    case Status::reserve_exceeds_quota:
        return "reserve exceeds quota";
    case Status::reserve_overcommit:
        return "reserve overcommit";
    case Status::quota_exceeded:
        return "quota exceeded";
    case Status::reserve_borrow_denied:
        return "reserve borrow denied";
    case Status::no_space:
        return "no space";
    case Status::range_not_allocated:
        return "range not allocated";
    case Status::range_in_use:
        return "range in use";
    case Status::checkpoint_invalid:
        return "invalid checkpoint";
    case Status::checkpoint_checksum:
        return "checkpoint checksum mismatch";
    case Status::io_error:
        return "I/O error";
    case Status::internal_error:
        return "internal error";
    }
    return "unknown status";
}

bool range_contains(const PhysicalRange& outer,
                    const PhysicalRange& inner) noexcept {
    if (outer.blocks == 0 || inner.blocks == 0) {
        return inner.blocks == 0;
    }
    if (outer.blocks >
        std::numeric_limits<std::uint64_t>::max() - outer.paddr) {
        return false;
    }
    if (inner.blocks >
        std::numeric_limits<std::uint64_t>::max() - inner.paddr) {
        return false;
    }
    const std::uint64_t outer_end = outer.paddr + outer.blocks;
    const std::uint64_t inner_end = inner.paddr + inner.blocks;
    return inner.paddr >= outer.paddr && inner_end <= outer_end;
}

bool ranges_overlap(const PhysicalRange& lhs,
                    const PhysicalRange& rhs) noexcept {
    if (lhs.blocks == 0 || rhs.blocks == 0) {
        return false;
    }
    if (lhs.blocks > std::numeric_limits<std::uint64_t>::max() - lhs.paddr ||
        rhs.blocks > std::numeric_limits<std::uint64_t>::max() - rhs.paddr) {
        return true;
    }
    return lhs.paddr < rhs.paddr + rhs.blocks &&
           rhs.paddr < lhs.paddr + lhs.blocks;
}

bool operator<(const OmapKey& lhs, const OmapKey& rhs) noexcept {
    if (lhs.oid != rhs.oid) {
        return lhs.oid < rhs.oid;
    }
    return lhs.xid < rhs.xid;
}

bool operator==(const OmapKey& lhs, const OmapKey& rhs) noexcept {
    return lhs.oid == rhs.oid && lhs.xid == rhs.xid;
}

namespace {

using ExtentMap = std::map<std::uint64_t, std::uint64_t>;

bool checked_add(std::uint64_t lhs, std::uint64_t rhs,
                 std::uint64_t& result) noexcept {
    if (rhs > std::numeric_limits<std::uint64_t>::max() - lhs) {
        return false;
    }
    result = lhs + rhs;
    return true;
}

std::uint64_t map_blocks(const ExtentMap& extents) noexcept {
    std::uint64_t total = 0;
    for (const auto& entry : extents) {
        const std::uint64_t length = entry.second - entry.first;
        if (length > std::numeric_limits<std::uint64_t>::max() - total) {
            return std::numeric_limits<std::uint64_t>::max();
        }
        total += length;
    }
    return total;
}

bool add_extent(ExtentMap& extents, std::uint64_t start,
                std::uint64_t blocks) {
    if (blocks == 0) {
        return false;
    }
    std::uint64_t end = 0;
    if (!checked_add(start, blocks, end)) {
        return false;
    }

    auto next = extents.lower_bound(start);
    if (next != extents.end() && next->first < end) {
        return false;
    }
    std::uint64_t merged_start = start;
    if (next != extents.begin()) {
        auto previous = std::prev(next);
        if (previous->second > start) {
            return false;
        }
        if (previous->second == start) {
            merged_start = previous->first;
            extents.erase(previous);
        }
    }
    while (true) {
        auto adjacent = extents.find(end);
        if (adjacent == extents.end()) {
            break;
        }
        end = adjacent->second;
        extents.erase(adjacent);
    }
    extents.emplace(merged_start, end);
    return true;
}

bool remove_extent(ExtentMap& extents, std::uint64_t start,
                   std::uint64_t blocks) {
    if (blocks == 0) {
        return false;
    }
    std::uint64_t end = 0;
    if (!checked_add(start, blocks, end)) {
        return false;
    }
    auto it = extents.upper_bound(start);
    if (it == extents.begin()) {
        return false;
    }
    --it;
    if (it->first > start || it->second < end) {
        return false;
    }
    const std::uint64_t old_start = it->first;
    const std::uint64_t old_end = it->second;
    extents.erase(it);
    if (old_start < start) {
        if (!add_extent(extents, old_start, start - old_start)) {
            return false;
        }
    }
    if (end < old_end) {
        if (!add_extent(extents, end, old_end - end)) {
            return false;
        }
    }
    return true;
}

bool contains_extent(const ExtentMap& extents, const PhysicalRange& range) {
    if (range.blocks == 0 ||
        range.blocks >
            std::numeric_limits<std::uint64_t>::max() - range.paddr) {
        return false;
    }
    const std::uint64_t end = range.paddr + range.blocks;
    auto it = extents.upper_bound(range.paddr);
    if (it == extents.begin()) {
        return false;
    }
    --it;
    return it->first <= range.paddr && it->second >= end;
}

void set_reason(std::string* reason, std::string text) {
    if (reason != nullptr) {
        *reason = std::move(text);
    }
}

class BinaryWriter {
public:
    void put_u8(std::uint8_t value) { data_.push_back(static_cast<char>(value)); }

    void put_u32(std::uint32_t value) {
        for (unsigned int shift = 0; shift < 32U; shift += 8U) {
            put_u8(static_cast<std::uint8_t>((value >> shift) & 0xffU));
        }
    }

    void put_u64(std::uint64_t value) {
        for (unsigned int shift = 0; shift < 64U; shift += 8U) {
            put_u8(static_cast<std::uint8_t>((value >> shift) & 0xffU));
        }
    }

    void put_raw(std::string_view bytes) {
        data_.append(bytes.data(), bytes.size());
    }

    void put_string(std::string_view text) {
        put_u64(static_cast<std::uint64_t>(text.size()));
        put_raw(text);
    }

    [[nodiscard]] std::string take() { return std::move(data_); }

private:
    std::string data_;
};

class BinaryReader {
public:
    explicit BinaryReader(std::string_view data) : data_(data) {}

    [[nodiscard]] bool ok() const noexcept { return ok_; }
    [[nodiscard]] std::size_t remaining() const noexcept {
        return data_.size() - position_;
    }

    bool read_u8(std::uint8_t& value) {
        if (!ok_ || remaining() < 1U) {
            ok_ = false;
            return false;
        }
        value = static_cast<std::uint8_t>(data_[position_]);
        ++position_;
        return true;
    }

    bool read_u32(std::uint32_t& value) {
        if (!ok_ || remaining() < 4U) {
            ok_ = false;
            return false;
        }
        value = 0;
        for (unsigned int shift = 0; shift < 32U; shift += 8U) {
            std::uint8_t byte = 0;
            if (!read_u8(byte)) {
                return false;
            }
            value |= static_cast<std::uint32_t>(byte) << shift;
        }
        return true;
    }

    bool read_u64(std::uint64_t& value) {
        if (!ok_ || remaining() < 8U) {
            ok_ = false;
            return false;
        }
        value = 0;
        for (unsigned int shift = 0; shift < 64U; shift += 8U) {
            std::uint8_t byte = 0;
            if (!read_u8(byte)) {
                return false;
            }
            value |= static_cast<std::uint64_t>(byte) << shift;
        }
        return true;
    }

    bool read_raw(std::string_view& bytes, std::size_t count) {
        if (!ok_ || count > remaining()) {
            ok_ = false;
            return false;
        }
        bytes = std::string_view(data_.data() + position_, count);
        position_ += count;
        return true;
    }

    bool read_string(std::string& text) {
        std::uint64_t length = 0;
        if (!read_u64(length)) {
            return false;
        }
        if (length > static_cast<std::uint64_t>(remaining())) {
            ok_ = false;
            return false;
        }
        std::string_view bytes;
        if (!read_raw(bytes, static_cast<std::size_t>(length))) {
            return false;
        }
        text.assign(bytes);
        return true;
    }

private:
    std::string_view data_;
    std::size_t position_ = 0;
    bool ok_ = true;
};

std::uint64_t checksum(std::string_view payload) noexcept {
    std::uint64_t hash = UINT64_C(14695981039346656037);
    for (char byte : payload) {
        hash ^= static_cast<std::uint64_t>(
            static_cast<unsigned char>(byte));
        hash *= UINT64_C(1099511628211);
    }
    return hash;
}

std::uint64_t u64_at(std::string_view data, std::size_t offset) noexcept {
    std::uint64_t value = 0;
    for (unsigned int index = 0; index < 8U; ++index) {
        value |= static_cast<std::uint64_t>(
                     static_cast<unsigned char>(data[offset + index]))
                 << (index * 8U);
    }
    return value;
}

void append_u64(std::string& data, std::uint64_t value) {
    for (unsigned int shift = 0; shift < 64U; shift += 8U) {
        data.push_back(static_cast<char>(
            static_cast<std::uint8_t>((value >> shift) & 0xffU)));
    }
}

bool verify_checksum(std::string_view document,
                     std::string_view& payload) noexcept {
    if (document.size() < 8U) {
        return false;
    }
    const std::size_t payload_size = document.size() - 8U;
    payload = document.substr(0, payload_size);
    return u64_at(document, payload_size) == checksum(payload);
}

bool ranges_are_partition(const ExtentMap& free_extents,
                          const ExtentMap& allocated_extents,
                          const std::map<Xid, ExtentMap>& pending_extents,
                          std::uint64_t total_blocks, std::string* reason) {
    ExtentMap occupied;
    auto insert_checked = [&](std::uint64_t start, std::uint64_t end,
                             const char* label) {
        if (start >= end || !add_extent(occupied, start, end - start)) {
            set_reason(reason, std::string(label) +
                                   " ranges overlap or are unsorted");
            return false;
        }
        return true;
    };

    for (const auto& extent : free_extents) {
        if (!insert_checked(extent.first, extent.second, "free")) {
            return false;
        }
    }
    for (const auto& extent : allocated_extents) {
        if (!insert_checked(extent.first, extent.second, "allocated")) {
            return false;
        }
    }
    for (const auto& group : pending_extents) {
        for (const auto& extent : group.second) {
            if (!insert_checked(extent.first, extent.second, "pending")) {
                return false;
            }
        }
    }

    if (total_blocks == 0) {
        if (!occupied.empty()) {
            set_reason(reason, "nonempty ranges for zero-sized container");
            return false;
        }
        return true;
    }
    std::uint64_t cursor = 0;
    for (const auto& extent : occupied) {
        if (extent.first != cursor || extent.second > total_blocks) {
            set_reason(reason, "space partition has a gap or out-of-range block");
            return false;
        }
        cursor = extent.second;
    }
    if (cursor != total_blocks) {
        set_reason(reason, "space partition does not cover the container");
        return false;
    }
    return true;
}

} // namespace

Status OmapIndex::add_version(Oid oid, Xid xid, std::uint64_t paddr,
                              std::uint64_t blocks) {
    if (blocks == 0 ||
        blocks > std::numeric_limits<std::uint64_t>::max() - paddr) {
        return Status::invalid_argument;
    }
    const OmapKey key{oid, xid};
    if (versions_.find(key) != versions_.end()) {
        return Status::duplicate_key;
    }
    OmapVersion version;
    version.key = key;
    version.physical.paddr = paddr;
    version.physical.blocks = blocks;
    const auto inserted = versions_.emplace(key, version);
    return inserted.second ? Status::ok : Status::duplicate_key;
}

Status OmapIndex::add_tombstone(Oid oid, Xid xid) {
    const OmapKey key{oid, xid};
    if (versions_.find(key) != versions_.end()) {
        return Status::duplicate_key;
    }
    OmapVersion version;
    version.key = key;
    version.tombstone = true;
    const auto inserted = versions_.emplace(key, version);
    return inserted.second ? Status::ok : Status::duplicate_key;
}

std::optional<PhysicalRange> OmapIndex::lookup(Oid oid,
                                               Xid snap_xid) const {
    auto it = versions_.upper_bound(OmapKey{oid, snap_xid});
    if (it == versions_.begin()) {
        return std::nullopt;
    }
    --it;
    if (it->first.oid != oid || it->second.tombstone ||
        it->second.reclaimed) {
        return std::nullopt;
    }
    return it->second.physical;
}

const OmapVersion* OmapIndex::find_exact(Oid oid, Xid xid) const {
    const auto it = versions_.find(OmapKey{oid, xid});
    if (it == versions_.end()) {
        return nullptr;
    }
    return &it->second;
}

std::vector<OmapVersion> OmapIndex::history(Oid oid) const {
    std::vector<OmapVersion> result;
    auto it = versions_.lower_bound(OmapKey{oid, 0});
    while (it != versions_.end() && it->first.oid == oid) {
        result.push_back(it->second);
        ++it;
    }
    return result;
}

std::vector<OmapVersion> OmapIndex::versions() const {
    std::vector<OmapVersion> result;
    result.reserve(versions_.size());
    for (const auto& entry : versions_) {
        result.push_back(entry.second);
    }
    return result;
}

std::size_t OmapIndex::version_count() const noexcept {
    return versions_.size();
}

Status OmapIndex::add_snapshot(Xid xid) {
    const auto inserted = snapshots_.insert(xid);
    return inserted.second ? Status::ok : Status::duplicate_snapshot;
}

Status OmapIndex::remove_snapshot(Xid xid) {
    if (snapshots_.erase(xid) == 0U) {
        return Status::snapshot_not_found;
    }
    return Status::ok;
}

bool OmapIndex::has_snapshot(Xid xid) const noexcept {
    return snapshots_.find(xid) != snapshots_.end();
}

const std::set<Xid>& OmapIndex::snapshots() const noexcept {
    return snapshots_;
}

std::vector<OmapVersion> OmapIndex::unreachable_versions(
    Xid current_xid, const std::set<Xid>& additional_readers) const {
    std::set<Xid> probes = snapshots_;
    probes.insert(current_xid);
    probes.insert(additional_readers.begin(), additional_readers.end());

    std::set<OmapKey> retained;
    auto it = versions_.begin();
    while (it != versions_.end()) {
        const Oid oid = it->first.oid;
        auto group_end = it;
        while (group_end != versions_.end() && group_end->first.oid == oid) {
            ++group_end;
        }
        for (Xid probe : probes) {
            auto candidate = versions_.upper_bound(OmapKey{oid, probe});
            if (candidate == versions_.begin()) {
                continue;
            }
            --candidate;
            if (candidate->first.oid == oid) {
                retained.insert(candidate->first);
            }
        }
        it = group_end;
    }

    std::vector<OmapVersion> result;
    for (const auto& entry : versions_) {
        if (!entry.second.tombstone && !entry.second.reclaimed &&
            retained.find(entry.first) == retained.end()) {
            result.push_back(entry.second);
        }
    }
    return result;
}

Status OmapIndex::mark_reclaimed(Oid oid, Xid xid) {
    auto it = versions_.find(OmapKey{oid, xid});
    if (it == versions_.end()) {
        return Status::invalid_argument;
    }
    if (it->second.tombstone) {
        return Status::invalid_argument;
    }
    if (it->second.reclaimed) {
        return Status::duplicate_key;
    }
    it->second.reclaimed = true;
    return Status::ok;
}

Spaceman::Spaceman(std::uint64_t total_blocks)
    : total_blocks_(total_blocks) {
    if (total_blocks_ > 0) {
        if (!add_extent(free_extents_, 0, total_blocks_)) {
            throw std::invalid_argument("unable to initialize free space");
        }
        free_blocks_ = total_blocks_;
    }
}

std::uint64_t Spaceman::total_blocks() const noexcept {
    return total_blocks_;
}

std::uint64_t Spaceman::free_blocks() const noexcept {
    return free_blocks_;
}

std::uint64_t Spaceman::pending_blocks() const noexcept {
    return pending_blocks_;
}

std::uint64_t Spaceman::allocated_blocks() const noexcept {
    if (free_blocks_ > total_blocks_ ||
        pending_blocks_ > total_blocks_ - free_blocks_) {
        return 0;
    }
    return total_blocks_ - free_blocks_ - pending_blocks_;
}

Xid Spaceman::min_live_xid() const noexcept {
    return min_live_xid_;
}

SpacemanStats Spaceman::stats() const noexcept {
    SpacemanStats result;
    result.total_blocks = total_blocks_;
    result.free_blocks = free_blocks_;
    result.pending_blocks = pending_blocks_;
    result.allocated_blocks = allocated_blocks();
    result.free_extent_count = free_extents_.size();
    result.pending_group_count = pending_extents_.size();
    std::size_t entries = 0;
    for (const auto& group : pending_extents_) {
        entries += group.second.size();
    }
    result.pending_entry_count = entries;
    return result;
}

std::vector<PhysicalRange> Spaceman::free_extents() const {
    std::vector<PhysicalRange> result;
    result.reserve(free_extents_.size());
    for (const auto& extent : free_extents_) {
        PhysicalRange range;
        range.paddr = extent.first;
        range.blocks = extent.second - extent.first;
        result.push_back(range);
    }
    return result;
}

std::vector<PhysicalRange> Spaceman::allocated_extents() const {
    std::vector<PhysicalRange> result;
    result.reserve(allocated_extents_.size());
    for (const auto& extent : allocated_extents_) {
        PhysicalRange range;
        range.paddr = extent.first;
        range.blocks = extent.second - extent.first;
        result.push_back(range);
    }
    return result;
}

std::vector<FreeQueueEntry> Spaceman::pending_queue() const {
    std::vector<FreeQueueEntry> result;
    for (const auto& group : pending_extents_) {
        for (const auto& extent : group.second) {
            FreeQueueEntry entry;
            entry.xid = group.first;
            entry.paddr = extent.first;
            entry.blocks = extent.second - extent.first;
            result.push_back(entry);
        }
    }
    return result;
}

Status Spaceman::allocate(std::uint64_t blocks, PhysicalRange& out) {
    if (blocks == 0) {
        return Status::invalid_argument;
    }
    for (const auto& extent : free_extents_) {
        const std::uint64_t available = extent.second - extent.first;
        if (available < blocks) {
            continue;
        }
        const std::uint64_t start = extent.first;
        if (!remove_extent(free_extents_, start, blocks)) {
            return Status::internal_error;
        }
        if (!add_extent(allocated_extents_, start, blocks)) {
            static_cast<void>(add_extent(free_extents_, start, blocks));
            return Status::internal_error;
        }
        free_blocks_ -= blocks;
        out.paddr = start;
        out.blocks = blocks;
        return Status::ok;
    }
    return Status::no_space;
}

Status Spaceman::release(Xid release_xid, const PhysicalRange& range) {
    if (range.blocks == 0 ||
        range.blocks >
            std::numeric_limits<std::uint64_t>::max() - range.paddr) {
        return Status::invalid_argument;
    }
    if (!contains_extent(allocated_extents_, range)) {
        return Status::range_not_allocated;
    }
    if (!remove_extent(allocated_extents_, range.paddr, range.blocks)) {
        return Status::internal_error;
    }

    auto& group = pending_extents_[release_xid];
    if (!add_extent(group, range.paddr, range.blocks)) {
        if (group.empty()) {
            pending_extents_.erase(release_xid);
        }
        static_cast<void>(
            add_extent(allocated_extents_, range.paddr, range.blocks));
        return Status::internal_error;
    }
    pending_blocks_ += range.blocks;
    if (release_xid < min_live_xid_) {
        return drain_pending();
    }
    return Status::ok;
}

Status Spaceman::advance_live_xid(Xid new_min_live_xid) {
    if (new_min_live_xid < min_live_xid_) {
        return Status::invalid_watermark;
    }
    min_live_xid_ = new_min_live_xid;
    return drain_pending();
}

Status Spaceman::drain_pending() {
    while (!pending_extents_.empty()) {
        auto first = pending_extents_.begin();
        if (first->first >= min_live_xid_) {
            break;
        }
        const Xid release_xid = first->first;
        ExtentMap group = std::move(first->second);
        pending_extents_.erase(first);

        std::uint64_t group_blocks = 0;
        for (const auto& extent : group) {
            const std::uint64_t length = extent.second - extent.first;
            if (!add_extent(free_extents_, extent.first, length)) {
                return Status::internal_error;
            }
            if (!checked_add(group_blocks, length, group_blocks)) {
                return Status::internal_error;
            }
        }
        if (group_blocks > pending_blocks_) {
            return Status::internal_error;
        }
        pending_blocks_ -= group_blocks;
        if (group_blocks > total_blocks_ - free_blocks_) {
            return Status::internal_error;
        }
        free_blocks_ += group_blocks;
        (void)release_xid;
    }
    return Status::ok;
}

bool Spaceman::check_invariants(std::string* reason) const {
    if (free_blocks_ != map_blocks(free_extents_)) {
        set_reason(reason, "free block counter does not match extents");
        return false;
    }
    const std::uint64_t allocated_size = map_blocks(allocated_extents_);
    std::uint64_t pending_size = 0;
    std::size_t pending_entries = 0;
    for (const auto& group : pending_extents_) {
        if (group.second.empty()) {
            set_reason(reason, "empty pending free-queue group");
            return false;
        }
        if (!checked_add(pending_size, map_blocks(group.second), pending_size)) {
            set_reason(reason, "pending block counter overflow");
            return false;
        }
        if (group.second.size() >
            std::numeric_limits<std::size_t>::max() - pending_entries) {
            set_reason(reason, "pending entry counter overflow");
            return false;
        }
        pending_entries += group.second.size();
    }
    if (pending_size != pending_blocks_) {
        set_reason(reason, "pending block counter does not match extents");
        return false;
    }
    std::uint64_t total = 0;
    if (!checked_add(free_blocks_, pending_blocks_, total) ||
        !checked_add(total, allocated_size, total) ||
        total != total_blocks_) {
        set_reason(reason, "free, pending and allocated blocks are not conserved");
        return false;
    }
    if (!ranges_are_partition(free_extents_, allocated_extents_,
                              pending_extents_, total_blocks_, reason)) {
        return false;
    }
    for (const auto& group : pending_extents_) {
        if (group.first < min_live_xid_) {
            set_reason(reason, "safe pending group was not drained");
            return false;
        }
    }
    return true;
}

std::string Spaceman::checkpoint() const {
    BinaryWriter writer;
    writer.put_raw("SPACEMN1");
    writer.put_u32(1);
    writer.put_u64(total_blocks_);
    writer.put_u64(min_live_xid_);

    writer.put_u64(static_cast<std::uint64_t>(free_extents_.size()));
    for (const auto& extent : free_extents_) {
        writer.put_u64(extent.first);
        writer.put_u64(extent.second - extent.first);
    }
    writer.put_u64(static_cast<std::uint64_t>(allocated_extents_.size()));
    for (const auto& extent : allocated_extents_) {
        writer.put_u64(extent.first);
        writer.put_u64(extent.second - extent.first);
    }
    writer.put_u64(static_cast<std::uint64_t>(pending_extents_.size()));
    for (const auto& group : pending_extents_) {
        writer.put_u64(group.first);
        writer.put_u64(static_cast<std::uint64_t>(group.second.size()));
        for (const auto& extent : group.second) {
            writer.put_u64(extent.first);
            writer.put_u64(extent.second - extent.first);
        }
    }
    std::string document = writer.take();
    append_u64(document, checksum(document));
    return document;
}

std::optional<Spaceman> Spaceman::restore(std::string_view checkpoint_doc,
                                         Status* error) {
    auto fail = [&](Status status) -> std::optional<Spaceman> {
        if (error != nullptr) {
            *error = status;
        }
        return std::nullopt;
    };
    std::string_view payload;
    if (!verify_checksum(checkpoint_doc, payload)) {
        return fail(Status::checkpoint_checksum);
    }
    BinaryReader reader(payload);
    std::string_view magic;
    if (!reader.read_raw(magic, 8U) || magic != "SPACEMN1") {
        return fail(Status::checkpoint_invalid);
    }
    std::uint32_t version = 0;
    std::uint64_t total = 0;
    std::uint64_t min_live = 0;
    if (!reader.read_u32(version) || version != 1U ||
        !reader.read_u64(total) || !reader.read_u64(min_live)) {
        return fail(Status::checkpoint_invalid);
    }
    Spaceman result(total);
    result.free_extents_.clear();
    result.allocated_extents_.clear();
    result.pending_extents_.clear();
    result.min_live_xid_ = min_live;

    std::uint64_t count = 0;
    if (!reader.read_u64(count)) {
        return fail(Status::checkpoint_invalid);
    }
    for (std::uint64_t index = 0; index < count; ++index) {
        std::uint64_t start = 0;
        std::uint64_t blocks = 0;
        if (!reader.read_u64(start) || !reader.read_u64(blocks) ||
            blocks == 0 || !add_extent(result.free_extents_, start, blocks)) {
            return fail(Status::checkpoint_invalid);
        }
    }
    if (!reader.read_u64(count)) {
        return fail(Status::checkpoint_invalid);
    }
    for (std::uint64_t index = 0; index < count; ++index) {
        std::uint64_t start = 0;
        std::uint64_t blocks = 0;
        if (!reader.read_u64(start) || !reader.read_u64(blocks) ||
            blocks == 0 ||
            !add_extent(result.allocated_extents_, start, blocks)) {
            return fail(Status::checkpoint_invalid);
        }
    }
    if (!reader.read_u64(count)) {
        return fail(Status::checkpoint_invalid);
    }
    for (std::uint64_t group_index = 0; group_index < count; ++group_index) {
        std::uint64_t xid = 0;
        std::uint64_t extent_count = 0;
        if (!reader.read_u64(xid) || !reader.read_u64(extent_count) ||
            extent_count == 0 ||
            result.pending_extents_.find(xid) != result.pending_extents_.end()) {
            return fail(Status::checkpoint_invalid);
        }
        ExtentMap group;
        for (std::uint64_t extent_index = 0; extent_index < extent_count;
             ++extent_index) {
            std::uint64_t start = 0;
            std::uint64_t blocks = 0;
            if (!reader.read_u64(start) || !reader.read_u64(blocks) ||
                blocks == 0 || !add_extent(group, start, blocks)) {
                return fail(Status::checkpoint_invalid);
            }
        }
        result.pending_extents_.emplace(xid, std::move(group));
    }
    if (!reader.ok() || reader.remaining() != 0U) {
        return fail(Status::checkpoint_invalid);
    }

    result.free_blocks_ = map_blocks(result.free_extents_);
    result.pending_blocks_ = 0;
    for (const auto& group : result.pending_extents_) {
        const std::uint64_t group_size = map_blocks(group.second);
        if (!checked_add(result.pending_blocks_, group_size,
                         result.pending_blocks_)) {
            return fail(Status::checkpoint_invalid);
        }
    }
    std::uint64_t allocated_size = map_blocks(result.allocated_extents_);
    std::uint64_t sum = 0;
    if (!checked_add(result.free_blocks_, result.pending_blocks_, sum) ||
        !checked_add(sum, allocated_size, sum) || sum != total) {
        return fail(Status::checkpoint_invalid);
    }
    if (!result.check_invariants(nullptr)) {
        return fail(Status::checkpoint_invalid);
    }
    if (error != nullptr) {
        *error = Status::ok;
    }
    return result;
}

CowContainer::CowContainer(std::uint64_t total_blocks,
                           std::uint64_t block_size)
    : total_blocks_(total_blocks), block_size_(block_size),
      spaceman_(total_blocks) {
    if (block_size_ == 0) {
        throw std::invalid_argument("block size must be nonzero");
    }
}

std::uint64_t CowContainer::total_blocks() const noexcept {
    return total_blocks_;
}

std::uint64_t CowContainer::block_size() const noexcept {
    return block_size_;
}

std::uint64_t CowContainer::min_live_xid() const noexcept {
    return spaceman_.min_live_xid();
}

ContainerStats CowContainer::stats() const noexcept {
    ContainerStats result;
    result.block_size = block_size_;
    result.total_blocks = total_blocks_;
    result.free_blocks = spaceman_.free_blocks();
    result.pending_blocks = spaceman_.pending_blocks();
    result.live_blocks = 0;
    std::size_t snapshots = 0;
    for (const auto& volume : volumes_) {
        if (result.live_blocks <=
            std::numeric_limits<std::uint64_t>::max() -
                volume.second.used_blocks) {
            result.live_blocks += volume.second.used_blocks;
        }
        if (snapshots <= std::numeric_limits<std::size_t>::max() -
                            volume.second.omap.snapshots().size()) {
            snapshots += volume.second.omap.snapshots().size();
        }
    }
    result.volume_count = volumes_.size();
    result.snapshot_count = snapshots;
    result.min_live_xid = spaceman_.min_live_xid();
    return result;
}

Status CowContainer::add_volume(const VolumeConfig& config) {
    if (config.name.empty() || config.quota_blocks > total_blocks_) {
        return Status::invalid_argument;
    }
    if (config.reserve_blocks > config.quota_blocks) {
        return Status::reserve_exceeds_quota;
    }
    if (volumes_.find(config.name) != volumes_.end()) {
        return Status::volume_already_exists;
    }
    std::uint64_t total_reserve = 0;
    for (const auto& volume : volumes_) {
        if (!checked_add(total_reserve, volume.second.config.reserve_blocks,
                         total_reserve)) {
            return Status::reserve_overcommit;
        }
    }
    std::uint64_t new_reserve = 0;
    if (!checked_add(total_reserve, config.reserve_blocks, new_reserve) ||
        new_reserve > total_blocks_) {
        return Status::reserve_overcommit;
    }
    VolumeState state;
    state.config = config;
    const auto inserted = volumes_.emplace(config.name, std::move(state));
    return inserted.second ? Status::ok : Status::volume_already_exists;
}

Status CowContainer::add_volume(std::string name,
                                std::uint64_t reserve_blocks,
                                std::uint64_t quota_blocks) {
    VolumeConfig config;
    config.name = std::move(name);
    config.reserve_blocks = reserve_blocks;
    config.quota_blocks = quota_blocks;
    return add_volume(config);
}

Status CowContainer::add_volume_bytes(std::string name,
                                      std::uint64_t reserve_bytes,
                                      std::uint64_t quota_bytes) {
    if (block_size_ == 0) {
        return Status::invalid_argument;
    }
    const std::uint64_t reserve_blocks =
        reserve_bytes / block_size_ +
        ((reserve_bytes % block_size_) == 0 ? 0U : 1U);
    const std::uint64_t quota_blocks = quota_bytes / block_size_;
    return add_volume(std::move(name), reserve_blocks, quota_blocks);
}

CowContainer::VolumeState* CowContainer::find_volume(
    std::string_view name) {
    auto it = volumes_.find(std::string(name));
    if (it == volumes_.end()) {
        return nullptr;
    }
    return &it->second;
}

const CowContainer::VolumeState* CowContainer::find_volume(
    std::string_view name) const {
    auto it = volumes_.find(std::string(name));
    if (it == volumes_.end()) {
        return nullptr;
    }
    return &it->second;
}

std::uint64_t CowContainer::volume_availability(
    const VolumeState& volume) const noexcept {
    std::uint64_t other_reserved = 0;
    for (const auto& entry : volumes_) {
        if (&entry.second == &volume) {
            continue;
        }
        const std::uint64_t reserve =
            entry.second.config.reserve_blocks > entry.second.used_blocks
                ? entry.second.config.reserve_blocks -
                      entry.second.used_blocks
                : 0U;
        if (reserve <= std::numeric_limits<std::uint64_t>::max() -
                           other_reserved) {
            other_reserved += reserve;
        }
    }
    const std::uint64_t free = spaceman_.free_blocks();
    return free > other_reserved ? free - other_reserved : 0U;
}

std::optional<VolumeStats> CowContainer::volume_stats(
    std::string_view name) const {
    const VolumeState* volume = find_volume(name);
    if (volume == nullptr) {
        return std::nullopt;
    }
    VolumeStats result;
    result.name = volume->config.name;
    result.reserve_blocks = volume->config.reserve_blocks;
    result.quota_blocks = volume->config.quota_blocks;
    result.used_blocks = volume->used_blocks;
    result.current_xid = volume->current_xid;
    result.snapshot_count = volume->omap.snapshots().size();
    std::size_t live = 0;
    for (const auto& version : volume->omap.versions()) {
        if (!version.tombstone && !version.reclaimed) {
            ++live;
        }
    }
    result.live_version_count = live;
    return result;
}

AllocationAvailability CowContainer::availability(
    std::string_view name, std::uint64_t blocks) const {
    AllocationAvailability result;
    const VolumeState* volume = find_volume(name);
    if (volume == nullptr) {
        return result;
    }
    result.quota_remaining =
        volume->used_blocks >= volume->config.quota_blocks
            ? 0U
            : volume->config.quota_blocks - volume->used_blocks;
    result.borrowable_blocks = volume_availability(*volume);
    result.max_blocks = std::min(result.quota_remaining,
                                 result.borrowable_blocks);
    result.allowed = blocks > 0 && blocks <= result.max_blocks;
    return result;
}

Status CowContainer::write_object(std::string_view volume_name, Oid oid,
                                  Xid xid, std::uint64_t blocks,
                                  PhysicalRange* out) {
    VolumeState* volume = find_volume(volume_name);
    if (volume == nullptr) {
        return Status::volume_not_found;
    }
    if (blocks == 0) {
        return Status::invalid_argument;
    }
    if (xid < volume->current_xid) {
        return Status::invalid_xid;
    }
    if (volume->omap.find_exact(oid, xid) != nullptr) {
        return Status::duplicate_key;
    }
    const std::uint64_t quota_remaining =
        volume->used_blocks >= volume->config.quota_blocks
            ? 0U
            : volume->config.quota_blocks - volume->used_blocks;
    if (blocks > quota_remaining) {
        return Status::quota_exceeded;
    }
    if (blocks > volume_availability(*volume)) {
        return Status::reserve_borrow_denied;
    }

    PhysicalRange allocated;
    Status status = spaceman_.allocate(blocks, allocated);
    if (status != Status::ok) {
        return status;
    }
    status = volume->omap.add_version(oid, xid, allocated.paddr,
                                      allocated.blocks);
    if (status != Status::ok) {
        static_cast<void>(spaceman_.release(xid, allocated));
        return status;
    }
    volume->used_blocks += blocks;
    volume->current_xid = xid;

    status = reclaim_locked(*volume);
    if (status != Status::ok) {
        return status;
    }
    status = refresh_watermark();
    if (status != Status::ok) {
        return status;
    }
    if (out != nullptr) {
        *out = allocated;
    }
    return Status::ok;
}

Status CowContainer::delete_object(std::string_view volume_name, Oid oid,
                                   Xid xid) {
    VolumeState* volume = find_volume(volume_name);
    if (volume == nullptr) {
        return Status::volume_not_found;
    }
    if (xid < volume->current_xid) {
        return Status::invalid_xid;
    }
    if (volume->omap.find_exact(oid, xid) != nullptr) {
        return Status::duplicate_key;
    }
    if (volume->omap.history(oid).empty()) {
        return Status::invalid_argument;
    }
    Status status = volume->omap.add_tombstone(oid, xid);
    if (status != Status::ok) {
        return status;
    }
    volume->current_xid = xid;
    status = reclaim_locked(*volume);
    if (status != Status::ok) {
        return status;
    }
    return refresh_watermark();
}

Status CowContainer::create_snapshot(std::string_view volume_name, Xid xid) {
    VolumeState* volume = find_volume(volume_name);
    if (volume == nullptr) {
        return Status::volume_not_found;
    }
    if (xid != volume->current_xid) {
        return Status::invalid_xid;
    }
    Status status = volume->omap.add_snapshot(xid);
    if (status != Status::ok) {
        return status;
    }
    return refresh_watermark();
}

Status CowContainer::delete_snapshot(std::string_view volume_name, Xid xid) {
    VolumeState* volume = find_volume(volume_name);
    if (volume == nullptr) {
        return Status::volume_not_found;
    }
    Status status = volume->omap.remove_snapshot(xid);
    if (status != Status::ok) {
        return status;
    }
    status = reclaim_locked(*volume);
    if (status != Status::ok) {
        return status;
    }
    return refresh_watermark();
}

std::vector<Xid> CowContainer::snapshot_xids(std::string_view volume_name) const {
    const VolumeState* volume = find_volume(volume_name);
    if (volume == nullptr) {
        return {};
    }
    const auto& snapshots = volume->omap.snapshots();
    return std::vector<Xid>(snapshots.begin(), snapshots.end());
}

std::optional<PhysicalRange> CowContainer::lookup(std::string_view volume_name,
                                                  Oid oid, Xid snap_xid) const {
    const VolumeState* volume = find_volume(volume_name);
    if (volume == nullptr) {
        return std::nullopt;
    }
    return volume->omap.lookup(oid, snap_xid);
}

std::vector<OmapVersion> CowContainer::omap_versions(
    std::string_view volume_name) const {
    const VolumeState* volume = find_volume(volume_name);
    if (volume == nullptr) {
        return {};
    }
    return volume->omap.versions();
}

std::vector<FreeQueueEntry> CowContainer::pending_queue() const {
    return spaceman_.pending_queue();
}

std::vector<PhysicalRange> CowContainer::free_extents() const {
    return spaceman_.free_extents();
}

const Spaceman& CowContainer::spaceman() const noexcept {
    return spaceman_;
}

Status CowContainer::begin_reader(Xid xid) {
    if (xid < spaceman_.min_live_xid()) {
        return Status::invalid_watermark;
    }
    auto it = active_readers_.find(xid);
    if (it == active_readers_.end()) {
        active_readers_.emplace(xid, 1U);
    } else {
        if (it->second == std::numeric_limits<std::uint64_t>::max()) {
            return Status::internal_error;
        }
        ++it->second;
    }
    return refresh_watermark();
}

Status CowContainer::end_reader(Xid xid) {
    auto it = active_readers_.find(xid);
    if (it == active_readers_.end()) {
        return Status::invalid_argument;
    }
    if (it->second > 1U) {
        --it->second;
    } else {
        active_readers_.erase(it);
    }
    for (auto& volume : volumes_) {
        const Status status = reclaim_locked(volume.second);
        if (status != Status::ok) {
            return status;
        }
    }
    return refresh_watermark();
}

Xid CowContainer::compute_min_live_xid() const noexcept {
    std::optional<Xid> minimum;
    auto consider = [&minimum](Xid xid) {
        if (!minimum.has_value() || xid < *minimum) {
            minimum = xid;
        }
    };
    for (const auto& volume : volumes_) {
        const auto& snapshots = volume.second.omap.snapshots();
        if (!snapshots.empty()) {
            consider(*snapshots.begin());
        }
        if (volume.second.current_xid > 0) {
            consider(volume.second.current_xid);
        }
    }
    if (!active_readers_.empty()) {
        consider(active_readers_.begin()->first);
    }
    return minimum.has_value() ? *minimum : 0U;
}

Status CowContainer::refresh_watermark() {
    const Xid candidate = compute_min_live_xid();
    if (candidate < spaceman_.min_live_xid()) {
        return Status::invalid_watermark;
    }
    return spaceman_.advance_live_xid(candidate);
}

Status CowContainer::reclaim_locked(VolumeState& volume) {
    std::set<Xid> readers;
    for (const auto& reader : active_readers_) {
        readers.insert(reader.first);
    }
    const std::vector<OmapVersion> unreachable =
        volume.omap.unreachable_versions(volume.current_xid, readers);
    for (const auto& version : unreachable) {
        Status status =
            spaceman_.release(volume.current_xid, version.physical);
        if (status != Status::ok) {
            return status;
        }
        if (version.physical.blocks > volume.used_blocks) {
            return Status::internal_error;
        }
        volume.used_blocks -= version.physical.blocks;
        status = volume.omap.mark_reclaimed(version.key.oid,
                                             version.key.xid);
        if (status != Status::ok) {
            return Status::internal_error;
        }
    }
    return Status::ok;
}

Status CowContainer::reclaim(std::string_view volume_name) {
    VolumeState* volume = find_volume(volume_name);
    if (volume == nullptr) {
        return Status::volume_not_found;
    }
    Status status = reclaim_locked(*volume);
    if (status != Status::ok) {
        return status;
    }
    return refresh_watermark();
}

bool CowContainer::verify_space_conservation(std::string* reason) const {
    if (!spaceman_.check_invariants(reason)) {
        return false;
    }
    const Xid expected_min_live = compute_min_live_xid();
    if (spaceman_.min_live_xid() != expected_min_live) {
        set_reason(reason, "Spaceman watermark does not match live xids");
        return false;
    }

    std::set<Xid> readers;
    for (const auto& reader : active_readers_) {
        readers.insert(reader.first);
    }
    ExtentMap live_extents;
    const auto allocated = spaceman_.allocated_extents();
    std::uint64_t live_total = 0;

    for (const auto& entry : volumes_) {
        const VolumeState& volume = entry.second;
        if (volume.used_blocks > volume.config.quota_blocks) {
            set_reason(reason, "volume usage exceeds its quota");
            return false;
        }
        std::uint64_t volume_live = 0;
        for (const Xid snapshot : volume.omap.snapshots()) {
            if (snapshot > volume.current_xid) {
                set_reason(reason, "snapshot xid is newer than the volume xid");
                return false;
            }
        }
        const std::vector<OmapVersion> versions = volume.omap.versions();
        for (const auto& version : versions) {
            if (version.key.xid > volume.current_xid) {
                set_reason(reason, "OMAP version xid is newer than volume xid");
                return false;
            }
            if (version.tombstone) {
                if (version.physical.blocks != 0 || version.reclaimed) {
                    set_reason(reason, "invalid tombstone state");
                    return false;
                }
                continue;
            }
            if (version.physical.blocks == 0 ||
                version.physical.blocks >
                    std::numeric_limits<std::uint64_t>::max() -
                        version.physical.paddr) {
                set_reason(reason, "invalid physical version range");
                return false;
            }
            if (version.reclaimed) {
                continue;
            }
            std::uint64_t new_live = 0;
            if (!checked_add(volume_live, version.physical.blocks, new_live) ||
                !checked_add(live_total, version.physical.blocks,
                             live_total)) {
                set_reason(reason, "live block counter overflow");
                return false;
            }
            volume_live = new_live;
            if (!add_extent(live_extents, version.physical.paddr,
                            version.physical.blocks)) {
                set_reason(reason, "overlapping live physical ranges");
                return false;
            }
            bool covered = false;
            for (const PhysicalRange& extent : allocated) {
                if (range_contains(extent, version.physical)) {
                    covered = true;
                    break;
                }
            }
            if (!covered) {
                set_reason(reason,
                           "live OMAP range is not in the allocated set");
                return false;
            }
        }
        if (volume_live != volume.used_blocks) {
            set_reason(reason,
                       "volume usage does not match live OMAP versions");
            return false;
        }
        if (!volume.omap
                 .unreachable_versions(volume.current_xid, readers)
                 .empty()) {
            set_reason(reason, "unreachable OMAP versions were not reclaimed");
            return false;
        }

        auto it = versions.begin();
        while (it != versions.end()) {
            const Oid oid = it->key.oid;
            auto group_end = it;
            while (group_end != versions.end() &&
                   group_end->key.oid == oid) {
                ++group_end;
            }
            std::set<Xid> probes = volume.omap.snapshots();
            probes.insert(volume.current_xid);
            probes.insert(readers.begin(), readers.end());
            for (Xid probe : probes) {
                const OmapVersion* visible = nullptr;
                for (auto candidate = it; candidate != group_end; ++candidate) {
                    if (candidate->key.xid <= probe) {
                        visible = &*candidate;
                    } else {
                        break;
                    }
                }
                if (visible != nullptr && !visible->tombstone &&
                    visible->reclaimed) {
                    set_reason(reason,
                               "a live snapshot or reader sees reclaimed data");
                    return false;
                }
            }
            it = group_end;
        }
    }

    std::uint64_t conserved = 0;
    if (!checked_add(spaceman_.free_blocks(), spaceman_.pending_blocks(),
                     conserved) ||
        !checked_add(conserved, live_total, conserved) ||
        conserved != total_blocks_) {
        set_reason(reason, "container free/pending/live blocks are not conserved");
        return false;
    }
    return true;
}

bool CowContainer::check_checkpoint_invariants(std::string* reason) const {
    return verify_space_conservation(reason);
}

std::string CowContainer::checkpoint() const {
    BinaryWriter writer;
    writer.put_raw("COWCONT1");
    writer.put_u32(1);
    writer.put_u64(block_size_);
    writer.put_u64(total_blocks_);
    writer.put_u64(static_cast<std::uint64_t>(volumes_.size()));
    for (const auto& entry : volumes_) {
        const VolumeState& volume = entry.second;
        writer.put_string(volume.config.name);
        writer.put_u64(volume.config.reserve_blocks);
        writer.put_u64(volume.config.quota_blocks);
        writer.put_u64(volume.used_blocks);
        writer.put_u64(volume.current_xid);

        writer.put_u64(
            static_cast<std::uint64_t>(volume.omap.snapshots().size()));
        for (Xid snapshot : volume.omap.snapshots()) {
            writer.put_u64(snapshot);
        }

        const std::vector<OmapVersion> versions = volume.omap.versions();
        writer.put_u64(static_cast<std::uint64_t>(versions.size()));
        for (const auto& version : versions) {
            writer.put_u64(version.key.oid);
            writer.put_u64(version.key.xid);
            writer.put_u64(version.physical.paddr);
            writer.put_u64(version.physical.blocks);
            std::uint8_t flags = 0;
            if (version.tombstone) {
                flags |= 0x01U;
            }
            if (version.reclaimed) {
                flags |= 0x02U;
            }
            writer.put_u8(flags);
        }
    }

    const std::string spaceman_checkpoint = spaceman_.checkpoint();
    writer.put_string(spaceman_checkpoint);
    writer.put_u64(static_cast<std::uint64_t>(active_readers_.size()));
    for (const auto& reader : active_readers_) {
        writer.put_u64(reader.first);
        writer.put_u64(reader.second);
    }

    std::string document = writer.take();
    append_u64(document, checksum(document));
    return document;
}

std::optional<CowContainer> CowContainer::restore(
    std::string_view checkpoint_doc, Status* error) {
    auto fail = [&](Status status) -> std::optional<CowContainer> {
        if (error != nullptr) {
            *error = status;
        }
        return std::nullopt;
    };
    std::string_view payload;
    if (!verify_checksum(checkpoint_doc, payload)) {
        return fail(Status::checkpoint_checksum);
    }

    BinaryReader reader(payload);
    std::string_view magic;
    std::uint32_t version = 0;
    std::uint64_t block_size = 0;
    std::uint64_t total_blocks = 0;
    if (!reader.read_raw(magic, 8U) || magic != "COWCONT1" ||
        !reader.read_u32(version) || version != 1U ||
        !reader.read_u64(block_size) || block_size == 0 ||
        !reader.read_u64(total_blocks)) {
        return fail(Status::checkpoint_invalid);
    }

    CowContainer result(total_blocks, block_size);
    result.volumes_.clear();
    std::uint64_t volume_count = 0;
    if (!reader.read_u64(volume_count)) {
        return fail(Status::checkpoint_invalid);
    }
    std::uint64_t total_reserve = 0;
    for (std::uint64_t index = 0; index < volume_count; ++index) {
        VolumeState volume;
        if (!reader.read_string(volume.config.name) ||
            !reader.read_u64(volume.config.reserve_blocks) ||
            !reader.read_u64(volume.config.quota_blocks) ||
            !reader.read_u64(volume.used_blocks) ||
            !reader.read_u64(volume.current_xid)) {
            return fail(Status::checkpoint_invalid);
        }
        if (volume.config.name.empty() ||
            volume.config.reserve_blocks > volume.config.quota_blocks ||
            volume.config.quota_blocks > total_blocks ||
            volume.used_blocks > volume.config.quota_blocks ||
            !checked_add(total_reserve, volume.config.reserve_blocks,
                         total_reserve) ||
            total_reserve > total_blocks ||
            result.volumes_.find(volume.config.name) !=
                result.volumes_.end()) {
            return fail(Status::checkpoint_invalid);
        }

        std::uint64_t snapshot_count = 0;
        if (!reader.read_u64(snapshot_count)) {
            return fail(Status::checkpoint_invalid);
        }
        for (std::uint64_t snapshot_index = 0;
             snapshot_index < snapshot_count; ++snapshot_index) {
            Xid snapshot = 0;
            if (!reader.read_u64(snapshot) ||
                snapshot > volume.current_xid ||
                volume.omap.add_snapshot(snapshot) != Status::ok) {
                return fail(Status::checkpoint_invalid);
            }
        }

        std::uint64_t version_count = 0;
        if (!reader.read_u64(version_count)) {
            return fail(Status::checkpoint_invalid);
        }
        for (std::uint64_t version_index = 0;
             version_index < version_count; ++version_index) {
            Oid oid = 0;
            Xid xid = 0;
            std::uint64_t paddr = 0;
            std::uint64_t blocks = 0;
            std::uint8_t flags = 0;
            if (!reader.read_u64(oid) || !reader.read_u64(xid) ||
                !reader.read_u64(paddr) || !reader.read_u64(blocks) ||
                !reader.read_u8(flags) || xid > volume.current_xid ||
                (flags & 0xfcU) != 0U) {
                return fail(Status::checkpoint_invalid);
            }
            const bool tombstone = (flags & 0x01U) != 0U;
            const bool reclaimed = (flags & 0x02U) != 0U;
            if (tombstone) {
                if (paddr != 0 || blocks != 0 || reclaimed ||
                    volume.omap.add_tombstone(oid, xid) != Status::ok) {
                    return fail(Status::checkpoint_invalid);
                }
            } else {
                if (blocks == 0 ||
                    volume.omap.add_version(oid, xid, paddr, blocks) !=
                        Status::ok) {
                    return fail(Status::checkpoint_invalid);
                }
                if (reclaimed &&
                    volume.omap.mark_reclaimed(oid, xid) != Status::ok) {
                    return fail(Status::checkpoint_invalid);
                }
            }
        }
        const auto inserted =
            result.volumes_.emplace(volume.config.name, std::move(volume));
        if (!inserted.second) {
            return fail(Status::checkpoint_invalid);
        }
    }

    std::string spaceman_document;
    if (!reader.read_string(spaceman_document)) {
        return fail(Status::checkpoint_invalid);
    }
    Status spaceman_status = Status::ok;
    auto restored_spaceman =
        Spaceman::restore(spaceman_document, &spaceman_status);
    if (!restored_spaceman.has_value() ||
        restored_spaceman->total_blocks() != total_blocks) {
        return fail(spaceman_status == Status::ok ? Status::checkpoint_invalid
                                                  : spaceman_status);
    }
    result.spaceman_ = std::move(*restored_spaceman);

    std::uint64_t reader_count = 0;
    if (!reader.read_u64(reader_count)) {
        return fail(Status::checkpoint_invalid);
    }
    for (std::uint64_t index = 0; index < reader_count; ++index) {
        Xid xid = 0;
        std::uint64_t references = 0;
        if (!reader.read_u64(xid) || !reader.read_u64(references) ||
            references == 0 ||
            result.active_readers_.find(xid) != result.active_readers_.end()) {
            return fail(Status::checkpoint_invalid);
        }
        result.active_readers_.emplace(xid, references);
    }
    if (!reader.ok() || reader.remaining() != 0U) {
        return fail(Status::checkpoint_invalid);
    }
    if (!result.check_checkpoint_invariants(nullptr)) {
        return fail(Status::checkpoint_invalid);
    }
    if (error != nullptr) {
        *error = Status::ok;
    }
    return result;
}

Status CowContainer::save_checkpoint_file(const std::string& path) const {
    const std::string document = checkpoint();
    const std::string temporary_path = path + ".tmp";
    std::ofstream file(temporary_path, std::ios::binary | std::ios::trunc);
    if (!file) {
        return Status::io_error;
    }
    file.write(document.data(), static_cast<std::streamsize>(document.size()));
    if (!file) {
        file.close();
        static_cast<void>(std::remove(temporary_path.c_str()));
        return Status::io_error;
    }
    file.close();
    if (!file) {
        static_cast<void>(std::remove(temporary_path.c_str()));
        return Status::io_error;
    }
    if (std::rename(temporary_path.c_str(), path.c_str()) != 0) {
        static_cast<void>(std::remove(temporary_path.c_str()));
        return Status::io_error;
    }
    return Status::ok;
}

std::optional<CowContainer> CowContainer::load_checkpoint_file(
    const std::string& path, Status* error) {
    std::ifstream file(path, std::ios::binary);
    if (!file) {
        if (error != nullptr) {
            *error = Status::io_error;
        }
        return std::nullopt;
    }
    const std::string document((std::istreambuf_iterator<char>(file)),
                               std::istreambuf_iterator<char>());
    if (!file && !file.eof()) {
        if (error != nullptr) {
            *error = Status::io_error;
        }
        return std::nullopt;
    }
    return restore(document, error);
}

} // namespace cowfs
