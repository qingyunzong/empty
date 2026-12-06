#include "hammer2/freemap.hpp"

#include <algorithm>
#include <stdexcept>
#include <unordered_set>

#include "hammer2/error.hpp"

namespace hammer2 {

namespace {

std::uint32_t floor_log2_byte_size(std::uint64_t bytes) {
    std::uint32_t shift = 0;
    while (shift < 32U && (std::uint64_t{1} << (shift + 1U)) <= bytes) {
        ++shift;
    }
    return shift;
}

} // namespace

Freemap::Freemap(std::uint64_t device_capacity, std::uint64_t data_base)
    : capacity_(device_capacity), data_base_(data_base) {
    if (capacity_ <= data_base_) {
        throw Hammer2Error("Freemap capacity must extend beyond the volume header area");
    }

    const std::uint64_t data_bytes = capacity_ - data_base_;
    const std::uint64_t total_granules = data_bytes / kGranuleSize;
    if (total_granules == 0) {
        throw Hammer2Error("Freemap data area is too small for one 16 KiB granule");
    }

    const std::uint32_t zone_count = static_cast<std::uint32_t>(
        (total_granules + static_cast<std::uint64_t>(kGranulesPerZone) - 1U) /
        static_cast<std::uint64_t>(kGranulesPerZone));

    zones_.reserve(zone_count);
    for (std::uint32_t zone_index = 0; zone_index < zone_count; ++zone_index) {
        Zone zone;
        zone.base_offset = data_base_ + static_cast<std::uint64_t>(zone_index) * kZoneSize;
        const std::uint64_t granules_before =
            static_cast<std::uint64_t>(zone_index) * kGranulesPerZone;
        zone.granule_count = static_cast<std::uint32_t>(
            std::min<std::uint64_t>(total_granules - granules_before, kGranulesPerZone));
        zone.state_bits.assign((static_cast<std::size_t>(zone.granule_count) + 3U) / 4U, 0U);
        zone.summary.base_offset = zone.base_offset;
        zone.summary.granule_count = zone.granule_count;
        refresh_summary(zone);
        zones_.push_back(std::move(zone));
    }
}

Allocation Freemap::allocate(std::uint32_t radix, std::uint64_t tid) {
    return allocate_with_state(radix, tid, GranuleState::Allocated);
}

Allocation Freemap::reserve(std::uint32_t radix, std::uint64_t tid) {
    return allocate_with_state(radix, tid, GranuleState::Reserved);
}

void Freemap::commit_reservation(std::uint64_t offset) {
    auto record_it = allocations_.find(offset);
    if (record_it == allocations_.end()) {
        throw Hammer2Error("cannot commit unknown Freemap reservation");
    }
    AllocationRecord& record = record_it->second;
    if (record.state != GranuleState::Reserved) {
        throw Hammer2Error("Freemap reservation is not in RESERVED state");
    }

    Zone& zone = zone_for_offset_mut(offset);
    const std::uint32_t local_start = static_cast<std::uint32_t>(
        (offset - zone.base_offset) / kGranuleSize);
    for (std::uint32_t index = 0; index < record.allocation.granules; ++index) {
        set_granule_state(zone, local_start + index, GranuleState::Allocated);
    }
    record.state = GranuleState::Allocated;
    refresh_summary(zone);
}

void Freemap::cancel_reservation(std::uint64_t offset) {
    auto record_it = allocations_.find(offset);
    if (record_it == allocations_.end()) {
        throw Hammer2Error("cannot cancel unknown Freemap reservation");
    }
    AllocationRecord& record = record_it->second;
    if (record.state != GranuleState::Reserved) {
        throw Hammer2Error("only a RESERVED Freemap extent can be cancelled");
    }

    Zone& zone = zone_for_offset_mut(offset);
    const std::uint32_t local_start = static_cast<std::uint32_t>(
        (offset - zone.base_offset) / kGranuleSize);
    for (std::uint32_t index = 0; index < record.allocation.granules; ++index) {
        set_granule_state(zone, local_start + index, GranuleState::Unalloc);
    }
    allocations_.erase(record_it);
    refresh_summary(zone);
}

void Freemap::mark_free_pending(std::uint64_t offset,
                                std::uint32_t radix,
                                std::uint64_t queued_tid,
                                std::uint64_t checkpoint_seq) {
    auto record_it = allocations_.find(offset);
    if (record_it == allocations_.end()) {
        throw Hammer2Error("cannot delay-free an unknown Freemap extent");
    }
    AllocationRecord& record = record_it->second;
    if (record.pending) {
        return;
    }
    if (record.state != GranuleState::Allocated) {
        throw Hammer2Error("only ALLOCATED extents can enter FREE_PENDING");
    }
    if (radix != 0 && radix != record.allocation.radix) {
        throw Hammer2Error("BlockRef radix does not match Freemap allocation");
    }

    Zone& zone = zone_for_offset_mut(offset);
    const std::uint32_t local_start = static_cast<std::uint32_t>(
        (offset - zone.base_offset) / kGranuleSize);
    for (std::uint32_t index = 0; index < record.allocation.granules; ++index) {
        set_granule_state(zone, local_start + index, GranuleState::FreePending);
    }

    record.state = GranuleState::FreePending;
    record.pending = true;
    pending_.push_back(PendingExtent{
        offset,
        record.allocation.radix,
        record.allocation.block_bytes,
        record.allocation.granules,
        queued_tid,
        checkpoint_seq});
    refresh_summary(zone);
}

ReclaimReport Freemap::reclaim_unreferenced(const std::vector<std::uint64_t>& referenced_offsets) {
    std::unordered_set<std::uint64_t> referenced;
    referenced.reserve(referenced_offsets.size() * 2U + 1U);
    for (const std::uint64_t offset : referenced_offsets) {
        referenced.insert(offset);
    }

    ReclaimReport report;
    std::vector<PendingExtent> still_pending;
    still_pending.reserve(pending_.size());

    for (const PendingExtent& extent : pending_) {
        if (referenced.find(extent.offset) != referenced.end()) {
            still_pending.push_back(extent);
            continue;
        }

        auto record_it = allocations_.find(extent.offset);
        if (record_it != allocations_.end()) {
            Zone& zone = zone_for_offset_mut(extent.offset);
            const std::uint32_t local_start = static_cast<std::uint32_t>(
                (extent.offset - zone.base_offset) / kGranuleSize);
            for (std::uint32_t index = 0; index < extent.granules; ++index) {
                set_granule_state(zone, local_start + index, GranuleState::Unalloc);
            }
            allocations_.erase(record_it);
            refresh_summary(zone);
        }

        report.reclaimed.push_back(extent);
        ++report.reclaimed_extents;
        report.reclaimed_granules += extent.granules;
        report.reclaimed_bytes += static_cast<std::uint64_t>(extent.granules) * kGranuleSize;
    }

    pending_.swap(still_pending);
    return report;
}

GranuleState Freemap::state_at_offset(std::uint64_t offset) const {
    const Zone& zone = zone_for_offset(offset);
    const std::uint32_t local_index = static_cast<std::uint32_t>(
        ((offset - zone.base_offset) / kGranuleSize) % kGranulesPerZone);
    return get_granule_state(zone, local_index);
}

const AllocationRecord* Freemap::find_allocation(std::uint64_t offset) const {
    auto it = allocations_.find(offset);
    return it == allocations_.end() ? nullptr : &it->second;
}

const std::vector<PendingExtent>& Freemap::pending_extents() const noexcept {
    return pending_;
}

std::vector<ZoneSummary> Freemap::zone_summaries() const {
    std::vector<ZoneSummary> result;
    result.reserve(zones_.size());
    for (const Zone& zone : zones_) {
        result.push_back(zone.summary);
    }
    return result;
}

ZoneSummary Freemap::zone_summary(std::size_t zone_index) const {
    if (zone_index >= zones_.size()) {
        throw Hammer2Error("Freemap zone index is out of range");
    }
    return zones_[zone_index].summary;
}

std::size_t Freemap::zone_count() const noexcept {
    return zones_.size();
}

std::uint64_t Freemap::data_base() const noexcept {
    return data_base_;
}

std::uint64_t Freemap::capacity() const noexcept {
    return capacity_;
}

Allocation Freemap::allocate_with_state(std::uint32_t radix,
                                        std::uint64_t tid,
                                        GranuleState initial_state) {
    if (!valid_block_radix(radix)) {
        throw Hammer2Error("Freemap only supports power-of-two radix 10..16");
    }

    const std::uint32_t block_bytes = block_size_from_radix(radix);
    const std::uint32_t units = granule_count_for_radix(radix);

    for (Zone& zone : zones_) {
        const std::int32_t start = find_free_run(zone, units);
        if (start < 0) {
            continue;
        }

        const std::uint64_t offset =
            zone.base_offset + static_cast<std::uint64_t>(static_cast<std::uint32_t>(start)) *
                                  kGranuleSize;
        for (std::uint32_t index = 0; index < units; ++index) {
            set_granule_state(zone, static_cast<std::uint32_t>(start) + index, initial_state);
        }

        Allocation allocation{offset, radix, block_bytes, units};
        AllocationRecord record{allocation, tid, initial_state, false};
        const auto inserted = allocations_.emplace(offset, record);
        if (!inserted.second) {
            throw Hammer2Error("Freemap returned an already tracked physical offset");
        }
        refresh_summary(zone);
        return allocation;
    }

    throw NoSpaceError("Freemap has no aligned contiguous UNALLOC run for requested radix");
}

std::int32_t Freemap::find_free_run(const Zone& zone, std::uint32_t units) const {
    for (std::uint32_t start = 0; start + units <= zone.granule_count; start += units) {
        bool available = true;
        for (std::uint32_t index = 0; index < units; ++index) {
            if (get_granule_state(zone, start + index) != GranuleState::Unalloc) {
                available = false;
                break;
            }
        }
        if (available) {
            return static_cast<std::int32_t>(start);
        }
    }
    return -1;
}

void Freemap::set_granule_state(Zone& zone,
                                std::uint32_t local_index,
                                GranuleState state) {
    if (local_index >= zone.granule_count) {
        throw Hammer2Error("Freemap granule index is outside its 4 MiB zone");
    }

    const std::size_t bit_index = static_cast<std::size_t>(local_index) * 2U;
    const std::size_t byte_index = bit_index / 8U;
    const unsigned shift = static_cast<unsigned>(bit_index % 8U);
    const std::uint8_t mask = static_cast<std::uint8_t>(0x3U << shift);
    const std::uint8_t value =
        static_cast<std::uint8_t>(static_cast<std::uint32_t>(state) << shift);
    zone.state_bits[byte_index] =
        static_cast<std::uint8_t>((zone.state_bits[byte_index] & static_cast<std::uint8_t>(~mask)) |
                                  value);
}

GranuleState Freemap::get_granule_state(const Zone& zone,
                                        std::uint32_t local_index) const {
    if (local_index >= zone.granule_count) {
        throw Hammer2Error("Freemap granule index is outside its 4 MiB zone");
    }

    const std::size_t bit_index = static_cast<std::size_t>(local_index) * 2U;
    const std::size_t byte_index = bit_index / 8U;
    const unsigned shift = static_cast<unsigned>(bit_index % 8U);
    return static_cast<GranuleState>(
        (static_cast<unsigned>(zone.state_bits[byte_index]) >> shift) & 0x3U);
}

void Freemap::refresh_summary(Zone& zone) {
    ZoneSummary& summary = zone.summary;
    summary.base_offset = zone.base_offset;
    summary.granule_count = zone.granule_count;
    summary.unalloc_granules = 0;
    summary.reserved_granules = 0;
    summary.allocated_granules = 0;
    summary.pending_granules = 0;
    summary.largest_free_run_granules = 0;

    std::uint32_t current_run = 0;
    for (std::uint32_t index = 0; index < zone.granule_count; ++index) {
        switch (get_granule_state(zone, index)) {
        case GranuleState::Unalloc:
            ++summary.unalloc_granules;
            ++current_run;
            summary.largest_free_run_granules =
                std::max(summary.largest_free_run_granules, current_run);
            break;
        case GranuleState::Reserved:
            ++summary.reserved_granules;
            current_run = 0;
            break;
        case GranuleState::Allocated:
            ++summary.allocated_granules;
            current_run = 0;
            break;
        case GranuleState::FreePending:
            ++summary.pending_granules;
            current_run = 0;
            break;
        }
    }

    summary.available_bytes =
        static_cast<std::uint64_t>(summary.unalloc_granules) * kGranuleSize;
    const std::uint64_t largest_free_bytes =
        static_cast<std::uint64_t>(summary.largest_free_run_granules) * kGranuleSize;
    summary.class_hint_radix =
        summary.largest_free_run_granules == 0
            ? 0U
            : std::min(kMaxBlockShift, floor_log2_byte_size(largest_free_bytes));
}

const Freemap::Zone& Freemap::zone_for_offset(std::uint64_t offset) const {
    if (offset < data_base_ || offset >= capacity_) {
        throw Hammer2Error("physical offset is outside Freemap-managed data area");
    }
    const std::uint64_t global_granule = (offset - data_base_) / kGranuleSize;
    const std::size_t zone_index =
        static_cast<std::size_t>(global_granule / kGranulesPerZone);
    if (zone_index >= zones_.size()) {
        throw Hammer2Error("physical offset maps to an unknown Freemap zone");
    }
    return zones_[zone_index];
}

Freemap::Zone& Freemap::zone_for_offset_mut(std::uint64_t offset) {
    return const_cast<Zone&>(static_cast<const Freemap&>(*this).zone_for_offset(offset));
}

} // namespace hammer2
