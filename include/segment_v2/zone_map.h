// Segment V2 embedded indexing library — page- and segment-level zone maps.
#pragma once

#include <cstdint>
#include <optional>
#include <vector>

#include "segment_v2/predicate.h"
#include "segment_v2/value.h"

namespace segment_v2 {

// Min/max/null summary of one column page, or of a whole segment.
// All-NULL pages are represented explicitly (has_null && !has_not_null) so
// that pruning can short-circuit without touching min/max.
struct ZoneMap {
    bool has_null = false;
    bool has_not_null = false;
    Value min;  // valid only when has_not_null
    Value max;  // valid only when has_not_null

    bool is_all_null() const noexcept {
        return has_null && !has_not_null;
    }

    void add_value(const Value& v) {
        if (value_is_null(v)) {
            has_null = true;
            return;
        }
        if (!has_not_null) {
            has_not_null = true;
            min = v;
            max = v;
        } else {
            if (compare_values(v, min) < 0) {
                min = v;
            }
            if (compare_values(v, max) > 0) {
                max = v;
            }
        }
    }

    // Merge another zone map of the same column type into this one.
    void merge(const ZoneMap& other) {
        has_null = has_null || other.has_null;
        if (other.has_not_null) {
            if (!has_not_null) {
                has_not_null = true;
                min = other.min;
                max = other.max;
            } else {
                if (compare_values(other.min, min) < 0) {
                    min = other.min;
                }
                if (compare_values(other.max, max) > 0) {
                    max = other.max;
                }
            }
        }
    }
};

class ZoneMapIndex {
public:
    ZoneMapIndex() = default;
    ZoneMapIndex(uint32_t column, std::vector<ZoneMap> page_maps);

    uint32_t num_pages() const noexcept {
        return static_cast<uint32_t>(page_maps_.size());
    }

    uint32_t column() const noexcept { return column_; }
    const ZoneMap& page_zone(uint32_t page) const { return page_maps_[page]; }
    const ZoneMap& segment_zone() const noexcept { return segment_zone_; }

    // True when no row inside the zone can satisfy the predicate.
    static bool can_prune(const ZoneMap& zone, const Predicate& pred);

    // DNF pruning over one zone. Returns false only when every conjunction is
    // independently prunable, i.e. the zone cannot contain any matching row.
    // The zone is assumed to describe every column referenced by the DNF.
    static bool can_prune_dnf(const ZoneMap& zone, const DNF& dnf);

    // Multi-column DNF pruning. A conjunction is prunable when at least one
    // referenced column's zone rules out its predicate on that column. A DNF
    // is prunable only when every conjunction is prunable.
    static bool can_prune_dnf_multi(
        const std::vector<ZoneMapIndex>& indexes, const DNF& dnf);

    // Page-level multi-column DNF pruning using each column's page zone.
    static bool page_can_prune_multi(
        const std::vector<ZoneMapIndex>& indexes, uint32_t page,
        const DNF& dnf);

    // Per-page pruning over a DNF; true means the page is eliminated.
    // Only predicates referencing this index's column are considered.
    bool page_can_prune(uint32_t page, const DNF& dnf) const;

    bool segment_can_prune(const DNF& dnf) const;

private:
    uint32_t column_ = 0;
    std::vector<ZoneMap> page_maps_;
    ZoneMap segment_zone_;
};

}  // namespace segment_v2
