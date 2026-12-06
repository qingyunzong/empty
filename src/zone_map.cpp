#include "segment_v2/zone_map.h"

#include <stdexcept>

namespace segment_v2 {

ZoneMapIndex::ZoneMapIndex(uint32_t column, std::vector<ZoneMap> page_maps)
    : column_(column), page_maps_(std::move(page_maps)) {
    for (const ZoneMap& zm : page_maps_) {
        segment_zone_.merge(zm);
    }
}

bool ZoneMapIndex::can_prune(const ZoneMap& zone, const Predicate& pred) {
    // Explicit null tests.
    if (pred.op == PredicateOp::IS_NULL) {
        return !zone.has_null;
    }
    if (pred.op == PredicateOp::IS_NOT_NULL) {
        return !zone.has_not_null;
    }

    // All-NULL page: every comparison predicate evaluates to UNKNOWN.
    if (zone.is_all_null()) {
        return true;
    }

    const Value& mn = zone.min;
    const Value& mx = zone.max;

    if (pred.op == PredicateOp::IN) {
        for (const Value& cand : pred.operands) {
            if (!value_is_null(cand) &&
                compare_values(cand, mn) >= 0 &&
                compare_values(cand, mx) <= 0) {
                return false;
            }
        }
        return true;
    }

    const Value& v = pred.operands[0];
    if (value_is_null(v)) {
        return true;
    }

    switch (pred.op) {
    case PredicateOp::EQ:
        // No value within [min, max] can equal v.
        return compare_values(v, mn) < 0 || compare_values(v, mx) > 0;
    case PredicateOp::NE:
        // v != v is false only when the page is uniformly equal to v; nulls
        // never satisfy NE, so a null-containing mixed page is never pruned.
        return !zone.has_null && compare_values(mn, mx) == 0 &&
               compare_values(mn, v) == 0;
    case PredicateOp::LT:
        // Need some x with x < v: impossible when min >= v.
        return compare_values(mn, v) >= 0;
    case PredicateOp::LE:
        // Need some x with x <= v: impossible when min > v.
        return compare_values(mn, v) > 0;
    case PredicateOp::GT:
        // Need some x with x > v: impossible when max <= v.
        return compare_values(mx, v) <= 0;
    case PredicateOp::GE:
        // Need some x with x >= v: impossible when max < v.
        return compare_values(mx, v) < 0;
    case PredicateOp::IN:
    case PredicateOp::IS_NULL:
    case PredicateOp::IS_NOT_NULL:
        break;
    }
    throw std::logic_error("unhandled predicate in zone map pruning");
}

bool ZoneMapIndex::can_prune_dnf(const ZoneMap& zone, const DNF& dnf) {
    if (dnf.empty()) {
        return false;
    }
    for (const Conjunction& conj : dnf) {
        bool conj_prunable = false;
        for (const Predicate& pred : conj) {
            if (can_prune(zone, pred)) {
                conj_prunable = true;
                break;
            }
        }
        if (!conj_prunable) {
            // At least one conjunction may match: keep the zone.
            return false;
        }
    }
    return true;
}

bool ZoneMapIndex::can_prune_dnf_multi(
    const std::vector<ZoneMapIndex>& indexes, const DNF& dnf) {
    if (dnf.empty()) {
        return false;
    }
    for (const Conjunction& conj : dnf) {
        bool conj_prunable = false;
        for (const Predicate& pred : conj) {
            const ZoneMapIndex& zmi = indexes.at(pred.column);
            if (can_prune(zmi.segment_zone_, pred)) {
                conj_prunable = true;
                break;
            }
        }
        if (!conj_prunable) {
            return false;
        }
    }
    return true;
}

bool ZoneMapIndex::page_can_prune(uint32_t page, const DNF& dnf) const {
    if (dnf.empty()) {
        return false;
    }
    for (const Conjunction& conj : dnf) {
        bool conj_prunable = false;
        bool referenced = false;
        for (const Predicate& pred : conj) {
            if (pred.column != column_) {
                continue;
            }
            referenced = true;
            if (can_prune(page_maps_[page], pred)) {
                conj_prunable = true;
                break;
            }
        }
        // If this conjunction does not touch our column, this index cannot
        // contribute evidence to prune it.
        if (!referenced || !conj_prunable) {
            return false;
        }
    }
    return true;
}

bool ZoneMapIndex::page_can_prune_multi(
    const std::vector<ZoneMapIndex>& indexes, uint32_t page,
    const DNF& dnf) {
    if (dnf.empty()) {
        return false;
    }
    for (const Conjunction& conj : dnf) {
        bool conj_prunable = false;
        for (const Predicate& pred : conj) {
            const ZoneMapIndex& zmi = indexes.at(pred.column);
            if (can_prune(zmi.page_maps_[page], pred)) {
                conj_prunable = true;
                break;
            }
        }
        if (!conj_prunable) {
            return false;
        }
    }
    return true;
}

bool ZoneMapIndex::segment_can_prune(const DNF& dnf) const {
    return can_prune_dnf(segment_zone_, dnf);
}

}  // namespace segment_v2
