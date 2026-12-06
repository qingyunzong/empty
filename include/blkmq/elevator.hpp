#pragma once

// Software elevator (per hctx).  Maintains LBA-ordered requests and performs
// front merge, back merge and cascaded (attempt) merges while honouring:
//   * same direction only (read/read or write/write),
//   * FUA / FLUSH barriers never merge and block merges across them,
//   * hardware max_sectors / max_segments limits.

#include <algorithm>
#include <cstdint>
#include <limits>
#include <map>
#include <set>
#include <vector>

#include "request.hpp"

namespace blkmq {

struct ElevatorLimits {
  std::uint32_t max_sectors = 256U;    // max sectors per merged request
  std::uint32_t max_segments = 16U;    // max scatter-gather segments
};

enum class InsertResult {
  kInserted,  // queued as a standalone request
  kMerged,    // absorbed into an existing request
  kRejected   // overlapping LBA with no legal merge
};

class Elevator {
 public:
  explicit Elevator(ElevatorLimits limits = {}) : limits_(limits) {}

  std::size_t size() const noexcept {
    return tree_.size() + barriers_.size();
  }
  bool empty() const noexcept { return tree_.empty() && barriers_.empty(); }

  // Insert a request.  On merge, absorbed requests (including r itself when it
  // is merged away) are appended to *absorbed, marked kMerged and must be
  // retired by the caller (their tags are released).  The returned request is
  // the surviving request; result is kMerged when any merge happened.
  InsertResult insert(Request* r,
                      std::vector<Request*>* absorbed = nullptr) {
    if (is_barrier(r->op)) {
      barrier_points_.insert(r->sector);
      barriers_.emplace(r->sector, r);
      return InsertResult::kInserted;
    }

    // Reject any bio whose [sector, end) overlaps an existing request, not
    // merely an identical start LBA: merged requests span many LBAs, so the
    // owning key may no longer equal r->sector.
    auto upper = tree_.lower_bound(r->sector);
    if (upper != tree_.end() && upper->second->sector < r->end_sector()) {
      return InsertResult::kRejected;
    }
    if (upper != tree_.begin()) {
      Request* prev = std::prev(upper)->second;
      if (prev->end_sector() > r->sector) {
        return InsertResult::kRejected;
      }
    }

    Request* survivor = r;
    bool merged_any = false;
    tree_.emplace(survivor->sector, survivor);

    // Repeatedly fold with neighbours until no legal merge remains.  The first
    // fold is a classic back/front merge; subsequent folds are the cascaded
    // attempt-merge chain.
    bool changed = true;
    while (changed) {
      changed = false;

      auto it = tree_.find(survivor->sector);
      // Back merge: predecessor ends exactly where survivor begins.
      if (it != tree_.begin()) {
        auto prev = std::prev(it);
        Request* pred = prev->second;
        if (can_merge(pred, survivor)) {
          // Fold full coverage: pred keeps the lowest start and extends to
          // the survivor's end (both may already be multi-bio requests).
          pred->nr_sectors = static_cast<std::uint32_t>(
              survivor->end_sector() - pred->sector);
          pred->segments += survivor->segments;
          retire(survivor, absorbed);
          tree_.erase(tree_.find(survivor->sector));
          survivor = pred;
          merged_any = changed = true;
          continue;
        }
      }

      it = tree_.find(survivor->sector);
      auto next = std::next(it);
      if (next != tree_.end()) {
        Request* succ = next->second;
        if (can_merge(survivor, succ)) {
          // Front merge: survivor (lower LBA) absorbs the successor.  The
          // survivor keeps its own start sector/key and just grows.
          survivor->nr_sectors = static_cast<std::uint32_t>(
              succ->end_sector() - survivor->sector);
          survivor->segments += succ->segments;
          retire(succ, absorbed);
          tree_.erase(next);
          merged_any = changed = true;
          continue;
        }
      }
    }

    return merged_any ? InsertResult::kMerged : InsertResult::kInserted;
  }

  // Dispatch order preserves software submission order (barriers stay put).
  Request* pop_front() {
    if (empty()) return nullptr;
    // Lowest LBA across both maps wins; ties favour the barrier so it drains
    // before the data request starting at the same sector.
    std::uint64_t data_key =
        tree_.empty() ? std::numeric_limits<std::uint64_t>::max()
                      : tree_.begin()->first;
    std::uint64_t bar_key =
        barriers_.empty() ? std::numeric_limits<std::uint64_t>::max()
                          : barriers_.begin()->first;
    Request* r;
    if (bar_key <= data_key) {
      r = barriers_.begin()->second;
      barriers_.erase(barriers_.begin());
      barrier_points_.erase(r->sector);
    } else {
      r = tree_.begin()->second;
      tree_.erase(tree_.begin());
    }
    return r;
  }

  std::vector<Request*> drain() {
    std::vector<Request*> out;
    out.reserve(size());
    while (!empty()) out.push_back(pop_front());
    return out;
  }

  const ElevatorLimits& limits() const noexcept { return limits_; }

  // Test helper: sum of sectors currently held.
  std::uint64_t total_sectors() const noexcept {
    std::uint64_t sum = 0U;
    for (const auto& kv : tree_) sum += kv.second->nr_sectors;
    for (const auto& kv : barriers_) sum += kv.second->nr_sectors;
    return sum;
  }

  bool has_barrier_at(std::uint64_t sector) const {
    return barrier_points_.count(sector) != 0U;
  }

 private:
  // 'first' directly precedes 'second' on the LBA axis and both may combine.
  bool can_merge(const Request* first, const Request* second) const {
    if (is_barrier(first->op) || is_barrier(second->op)) return false;
    if (first->op != second->op) return false;
    const bool adjacent = first->end_sector() == second->sector;
    if (!adjacent) return false;
    const std::uint64_t sectors =
        static_cast<std::uint64_t>(first->nr_sectors) + second->nr_sectors;
    const std::uint64_t segments =
        static_cast<std::uint64_t>(first->segments) + second->segments;
    if (sectors > limits_.max_sectors) return false;
    if (segments > limits_.max_segments) return false;

    const std::uint64_t lo = first->sector;
    const std::uint64_t hi = second->end_sector();
    // Reject if a barrier point lies inside the merged coverage.
    auto bp = barrier_points_.lower_bound(lo);
    if (bp != barrier_points_.end() && *bp < hi) return false;
    return true;
  }

  void retire(Request* r, std::vector<Request*>* absorbed) {
    r->state = ReqState::kMerged;
    if (absorbed) absorbed->push_back(r);
  }

  ElevatorLimits limits_;
  std::map<std::uint64_t, Request*> tree_;
  std::map<std::uint64_t, Request*> barriers_;
  std::set<std::uint64_t> barrier_points_;
};

}  // namespace blkmq
