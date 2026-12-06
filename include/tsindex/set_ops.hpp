#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <queue>
#include <utility>
#include <vector>

#include "tsindex/posting_list.hpp"

namespace tsindex {

struct SetOpStats {
    std::uint64_t rounds = 0;
    std::uint64_t advance_calls = 0;
    std::uint64_t step_calls = 0;
    std::uint64_t blocks_decoded = 0;
    std::uint64_t blocks_skipped = 0;
    std::size_t result_size = 0;
};

inline void CollectIteratorStats(const PostingIterator& it, SetOpStats& stats) {
    const IteratorStats& s = it.Stats();
    stats.advance_calls += s.advance_calls;
    stats.step_calls += s.step_calls;
    stats.blocks_decoded += s.blocks_decoded;
    stats.blocks_skipped += s.blocks_skipped;
}

// Skip-pointer intersection of two sorted compressed posting lists.
inline std::vector<Tsid> IntersectPostingLists(const PostingList& left,
                                                const PostingList& right,
                                                SetOpStats* stats = nullptr) {
    std::vector<Tsid> result;
    PostingIterator a = left.begin();
    PostingIterator b = right.begin();
    while (a.Valid() && b.Valid()) {
        if (stats != nullptr) {
            ++stats->rounds;
        }
        const Tsid x = a.Value();
        const Tsid y = b.Value();
        if (x == y) {
            result.push_back(x);
            a.Next();
            b.Next();
        } else if (x < y) {
            a.Advance(y);
        } else {
            b.Advance(x);
        }
    }
    if (stats != nullptr) {
        CollectIteratorStats(a, *stats);
        CollectIteratorStats(b, *stats);
        stats->result_size = result.size();
    }
    return result;
}

// Sorted union (merge) of two posting lists.
inline std::vector<Tsid> UnionPostingLists(const PostingList& left,
                                           const PostingList& right,
                                           SetOpStats* stats = nullptr) {
    std::vector<Tsid> result;
    result.reserve(left.size() + right.size());
    PostingIterator a = left.begin();
    PostingIterator b = right.begin();
    while (a.Valid() && b.Valid()) {
        if (stats != nullptr) {
            ++stats->rounds;
        }
        const Tsid x = a.Value();
        const Tsid y = b.Value();
        if (x < y) {
            result.push_back(x);
            a.Next();
        } else if (y < x) {
            result.push_back(y);
            b.Next();
        } else {
            result.push_back(x);
            a.Next();
            b.Next();
        }
    }
    while (a.Valid()) {
        result.push_back(a.Value());
        a.Next();
    }
    while (b.Valid()) {
        result.push_back(b.Value());
        b.Next();
    }
    if (stats != nullptr) {
        CollectIteratorStats(a, *stats);
        CollectIteratorStats(b, *stats);
        stats->result_size = result.size();
    }
    return result;
}

// Sorted difference left - right. The right iterator uses Advance to skip
// whole compressed blocks that cannot contain the current left value.
inline std::vector<Tsid> DifferencePostingLists(const PostingList& left,
                                                const PostingList& right,
                                                SetOpStats* stats = nullptr) {
    std::vector<Tsid> result;
    result.reserve(left.size());
    PostingIterator a = left.begin();
    PostingIterator b = right.begin();
    while (a.Valid()) {
        if (!b.Valid()) {
            result.push_back(a.Value());
            a.Next();
            continue;
        }
        if (stats != nullptr) {
            ++stats->rounds;
        }
        const Tsid x = a.Value();
        const Tsid y = b.Value();
        if (x < y) {
            result.push_back(x);
            a.Next();
        } else if (x > y) {
            b.Advance(x);
        } else {
            a.Next();
            b.Next();
        }
    }
    if (stats != nullptr) {
        CollectIteratorStats(a, *stats);
        CollectIteratorStats(b, *stats);
        stats->result_size = result.size();
    }
    return result;
}

// Multi-way skip-pointer intersection. The input lists are dynamically ordered
// by cardinality (smallest first) so the tightest predicate drives the
// coordination; all other iterators gallop to the running maximum target via
// block-max skipping.
inline std::vector<Tsid> MultiIntersect(std::vector<const PostingList*> lists,
                                        SetOpStats* stats = nullptr) {
    std::vector<Tsid> result;
    if (lists.empty()) {
        return result;
    }
    std::sort(lists.begin(), lists.end(),
              [](const PostingList* a, const PostingList* b) {
                  if (a->size() != b->size()) {
                      return a->size() < b->size();
                  }
                  return a < b;
              });

    std::vector<PostingIterator> iterators;
    iterators.reserve(lists.size());
    for (const PostingList* list : lists) {
        iterators.push_back(list->begin());
    }

    while (true) {
        bool all_valid = true;
        Tsid target = 0;
        for (PostingIterator& it : iterators) {
            if (!it.Valid()) {
                all_valid = false;
                break;
            }
            target = std::max(target, it.Value());
        }
        if (!all_valid) {
            break;
        }
        if (stats != nullptr) {
            ++stats->rounds;
        }
        for (PostingIterator& it : iterators) {
            if (it.Value() < target) {
                if (!it.Advance(target)) {
                    all_valid = false;
                    break;
                }
            }
        }
        if (!all_valid) {
            break;
        }
        Tsid maximum = 0;
        for (const PostingIterator& it : iterators) {
            maximum = std::max(maximum, it.Value());
        }
        if (maximum == target) {
            result.push_back(target);
            for (PostingIterator& it : iterators) {
                it.Next();
            }
        }
    }

    if (stats != nullptr) {
        for (const PostingIterator& it : iterators) {
            CollectIteratorStats(it, *stats);
        }
        stats->result_size = result.size();
    }
    return result;
}

// K-way sorted union of many disjoint/overlapping posting lists using a
// min-heap over iterator heads. Each TSID is emitted at most once.
inline std::vector<Tsid> MultiUnion(const std::vector<const PostingList*>& lists,
                                    SetOpStats* stats = nullptr) {
    std::vector<Tsid> result;
    if (lists.empty()) {
        return result;
    }
    std::size_t total = 0;
    for (const PostingList* list : lists) {
        total += list->size();
    }
    result.reserve(total);

    std::vector<PostingIterator> iterators;
    iterators.reserve(lists.size());
    using HeapEntry = std::pair<Tsid, std::size_t>;
    std::priority_queue<HeapEntry, std::vector<HeapEntry>,
                        std::greater<HeapEntry>>
        heap;
    for (std::size_t i = 0; i < lists.size(); ++i) {
        iterators.push_back(lists[i]->begin());
        if (iterators[i].Valid()) {
            heap.push({iterators[i].Value(), i});
        }
    }

    while (!heap.empty()) {
        const HeapEntry top = heap.top();
        heap.pop();
        const Tsid value = top.first;
        const std::size_t index = top.second;
        if (result.empty() || result.back() != value) {
            result.push_back(value);
        }
        PostingIterator& it = iterators[index];
        it.Next();
        if (it.Valid()) {
            heap.push({it.Value(), index});
        }
        if (stats != nullptr) {
            ++stats->rounds;
        }
    }

    if (stats != nullptr) {
        for (const PostingIterator& it : iterators) {
            CollectIteratorStats(it, *stats);
        }
        stats->result_size = result.size();
    }
    return result;
}

}  // namespace tsindex
