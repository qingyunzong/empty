#pragma once

#include <cstdint>
#include <unordered_map>
#include <vector>

#include "hammer2/blockref.hpp"

namespace hammer2 {

struct Allocation {
    std::uint64_t offset = 0;
    std::uint32_t radix = 0;
    std::uint32_t block_bytes = 0;
    std::uint32_t granules = 0;
};

struct AllocationRecord {
    Allocation allocation;
    std::uint64_t tid = 0;
    GranuleState state = GranuleState::Allocated;
    bool pending = false;
};

struct PendingExtent {
    std::uint64_t offset = 0;
    std::uint32_t radix = 0;
    std::uint32_t block_bytes = 0;
    std::uint32_t granules = 0;
    std::uint64_t queued_tid = 0;
    std::uint64_t checkpoint_seq = 0;
};

struct ZoneSummary {
    std::uint64_t base_offset = 0;
    std::uint32_t granule_count = 0;
    std::uint32_t unalloc_granules = 0;
    std::uint32_t reserved_granules = 0;
    std::uint32_t allocated_granules = 0;
    std::uint32_t pending_granules = 0;
    std::uint64_t available_bytes = 0;
    std::uint32_t largest_free_run_granules = 0;
    std::uint32_t class_hint_radix = 0;
};

struct ReclaimReport {
    std::vector<PendingExtent> reclaimed;
    std::uint64_t reclaimed_extents = 0;
    std::uint64_t reclaimed_granules = 0;
    std::uint64_t reclaimed_bytes = 0;
};

class Freemap {
public:
    Freemap(std::uint64_t device_capacity,
            std::uint64_t data_base = kStorageDataBase);

    Allocation allocate(std::uint32_t radix, std::uint64_t tid = 0);
    Allocation reserve(std::uint32_t radix, std::uint64_t tid = 0);
    void commit_reservation(std::uint64_t offset);
    void cancel_reservation(std::uint64_t offset);

    void mark_free_pending(std::uint64_t offset,
                           std::uint32_t radix,
                           std::uint64_t queued_tid = 0,
                           std::uint64_t checkpoint_seq = 0);

    ReclaimReport reclaim_unreferenced(const std::vector<std::uint64_t>& referenced_offsets);

    GranuleState state_at_offset(std::uint64_t offset) const;
    const AllocationRecord* find_allocation(std::uint64_t offset) const;
    const std::vector<PendingExtent>& pending_extents() const noexcept;
    std::vector<ZoneSummary> zone_summaries() const;
    ZoneSummary zone_summary(std::size_t zone_index) const;
    std::size_t zone_count() const noexcept;
    std::uint64_t data_base() const noexcept;
    std::uint64_t capacity() const noexcept;

private:
    struct Zone {
        std::uint64_t base_offset = 0;
        std::uint32_t granule_count = 0;
        std::vector<std::uint8_t> state_bits;
        ZoneSummary summary;
    };

    Allocation allocate_with_state(std::uint32_t radix,
                                   std::uint64_t tid,
                                   GranuleState initial_state);
    std::int32_t find_free_run(const Zone& zone, std::uint32_t units) const;
    void set_granule_state(Zone& zone, std::uint32_t local_index, GranuleState state);
    GranuleState get_granule_state(const Zone& zone, std::uint32_t local_index) const;
    void refresh_summary(Zone& zone);
    const Zone& zone_for_offset(std::uint64_t offset) const;
    Zone& zone_for_offset_mut(std::uint64_t offset);

    std::uint64_t capacity_;
    std::uint64_t data_base_;
    std::vector<Zone> zones_;
    std::unordered_map<std::uint64_t, AllocationRecord> allocations_;
    std::vector<PendingExtent> pending_;
};

} // namespace hammer2
