#include "bcfs/snapshot.h"

#include <algorithm>

namespace bcfs {

SnapshotResolver::SnapshotResolver(const BTree& tree,
                                   std::vector<SnapshotInfo> snapshot_table)
    : tree_(tree), table_(std::move(snapshot_table)) {}

std::vector<uint32_t> SnapshotResolver::ancestry_chain(
    uint32_t snapshot) const {
    std::vector<uint32_t> chain;
    uint32_t cur = snapshot;
    for (std::size_t guard = 0; guard <= table_.size() + 1; ++guard) {
        chain.push_back(cur);
        auto it = std::find_if(table_.begin(), table_.end(),
                               [&](const SnapshotInfo& info) {
                                   return info.id == cur;
                               });
        if (it == table_.end()) break;  // live head / unknown: chain ends
        if (it->parent == 0) break;     // oldest generation reached
        cur = it->parent;
    }
    return chain;
}

std::vector<DataSlice> SnapshotResolver::read_range(uint64_t inode,
                                                    uint32_t snapshot,
                                                    uint64_t lo,
                                                    uint64_t hi) const {
    if (hi <= lo) return {};
    std::vector<uint32_t> chain = ancestry_chain(snapshot);

    // uncovered[p] tracks the next logical position still needing data.
    uint64_t cursor = lo;
    std::vector<DataSlice> out;

    while (cursor < hi) {
        uint64_t advanced_from = cursor;
        for (uint32_t gen : chain) {
            std::vector<BKey> extents = tree_.enumerate(inode, gen);
            const BKey* hit = nullptr;
            uint64_t child_resume = hi;
            for (const BKey& b : extents) {
                if (b.offset_start <= cursor && b.key.offset_end > cursor) {
                    hit = &b;
                    break;
                }
            }
            if (hit == nullptr) continue;  // gap here: try an older ancestor
            const BKey& b = *hit;
            // Any younger generation that starts inside this slice wins the
            // tail starting at its next extent, so stop before that point.
            for (uint32_t younger : chain) {
                if (younger == gen) break;
                for (const BKey& y : tree_.enumerate(inode, younger)) {
                    if (y.offset_start > cursor &&
                        y.offset_start < b.key.offset_end) {
                        child_resume = std::min(child_resume, y.offset_start);
                    }
                }
            }
            uint64_t slice_hi =
                std::min({hi, b.key.offset_end, child_resume});
            if (b.is_whiteout()) {
                // Child-generation tombstone: masks every ancestor.
                out.push_back(DataSlice{cursor, slice_hi, gen, 0, true});
            } else {
                uint64_t phys = b.phys_addr + (cursor - b.offset_start);
                out.push_back(DataSlice{cursor, slice_hi, gen, phys, false});
            }
            cursor = slice_hi;
            break;  // restart the ancestor walk at the next logical position
        }
        if (cursor == advanced_from) {
            // No generation covers this position: report a sparse hole.
            out.push_back(DataSlice{cursor, hi, 0, 0, true});
            cursor = hi;
        }
    }

    // Coalesce adjacent compatible slices for a compact result.
    std::vector<DataSlice> merged;
    for (const DataSlice& s : out) {
        if (!merged.empty() && merged.back().hi == s.lo &&
            merged.back().source_snapshot == s.source_snapshot &&
            merged.back().is_hole == s.is_hole &&
            (merged.back().is_hole ||
             merged.back().phys_addr +
                     (merged.back().hi - merged.back().lo) ==
                 s.phys_addr)) {
            merged.back().hi = s.hi;
        } else {
            merged.push_back(s);
        }
    }
    return merged;
}

}  // namespace bcfs
