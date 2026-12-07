#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <stdexcept>
#include <unordered_map>
#include <utility>
#include <vector>

namespace heavyhitters {

template <typename Key, typename Hash = std::hash<Key>, typename KeyEqual = std::equal_to<Key>>
class MisraGriesSummary {
public:
    using key_type = Key;
    using hash_type = Hash;
    using key_equal_type = KeyEqual;

    struct Entry {
        Key key;
        std::uint64_t count;
        std::uint64_t lower_bound;
        std::uint64_t upper_bound;
    };

    explicit MisraGriesSummary(std::size_t capacity, Hash hash = Hash(), KeyEqual equal = KeyEqual())
        : capacity_(capacity),
          entries_(0, hash, equal),
          heap_positions_(0, hash, equal),
          decrement_total_(0),
          total_weight_(0) {
        if (capacity == 0) {
            throw std::invalid_argument("MisraGriesSummary capacity must be positive");
        }
        entries_.reserve(capacity + 1);
        heap_positions_.reserve(capacity + 1);
    }

    std::size_t capacity() const { return capacity_; }
    std::size_t size() const { return entries_.size(); }
    std::uint64_t total_weight() const { return total_weight_; }
    std::uint64_t decrement_total() const { return decrement_total_; }
    std::uint64_t error_bound() const { return decrement_total_; }

    bool contains(const Key& key) const {
        return entries_.find(key) != entries_.end();
    }

    std::uint64_t estimate(const Key& key) const {
        auto found = entries_.find(key);
        return found == entries_.end() ? 0 : found->second.raw_count;
    }

    std::uint64_t lower_bound(const Key& key) const { return estimate(key); }

    std::uint64_t upper_bound(const Key& key) const {
        std::uint64_t estimate_count = estimate(key);
        if (std::numeric_limits<std::uint64_t>::max() - estimate_count <= decrement_total_) {
            return total_weight_;
        }
        return std::min(estimate_count + decrement_total_, total_weight_);
    }

    void update(const Key& key, std::uint64_t weight = 1) {
        if (weight == 0) {
            throw std::invalid_argument("MisraGries update weight must be positive");
        }
        total_weight_ = saturated_add(total_weight_, weight);
        auto found = entries_.find(key);
        if (found == entries_.end()) {
            insert_effective(key, weight);
        } else {
            HeapNode& node = heap_[found->second.heap_index];
            node.raw_count += weight;
            found->second.raw_count = node.raw_count;
            sift_down(found->second.heap_index);
        }
        evict_if_needed();
    }

    static MisraGriesSummary merge(const MisraGriesSummary& left,
                                   const MisraGriesSummary& right) {
        if (left.capacity_ != right.capacity_) {
            throw std::invalid_argument("MisraGries summaries must have equal capacity to merge");
        }

        MisraGriesSummary result(left.capacity_, left.entries_.hash_function(),
                                 left.entries_.key_eq());
        result.total_weight_ = saturated_add(left.total_weight_, right.total_weight_);
        result.decrement_total_ = saturated_add(left.decrement_total_, right.decrement_total_);
        left.append_effective_counts(result);
        right.append_effective_counts(result);
        result.prune_if_needed();
        return result;
    }

    std::vector<Entry> entries() const {
        std::vector<Entry> result;
        result.reserve(entries_.size());
        for (const auto& item : entries_) {
            const Key& key = item.first;
            std::uint64_t count = item.second.raw_count;
            result.push_back({key, count, count, upper_bound(key)});
        }
        std::sort(result.begin(), result.end(),
                  [](const Entry& left, const Entry& right) {
                      return left.count > right.count;
                  });
        return result;
    }

    std::vector<Entry> heavy_hitters(std::uint64_t threshold) const {
        std::vector<Entry> result;
        for (const Entry& entry : entries()) {
            if (entry.upper_bound >= threshold) {
                result.push_back(entry);
            }
        }
        return result;
    }

private:
    struct EntryState {
        std::uint64_t raw_count;
        std::size_t heap_index;
    };

    struct HeapNode {
        Key key;
        std::uint64_t raw_count;
    };

    static std::uint64_t saturated_add(std::uint64_t left, std::uint64_t right) {
        if (std::numeric_limits<std::uint64_t>::max() - left < right) {
            return std::numeric_limits<std::uint64_t>::max();
        }
        return left + right;
    }

    void swap_nodes(std::size_t first, std::size_t second) {
        using std::swap;
        swap(heap_[first], heap_[second]);
        heap_positions_.find(heap_[first].key)->second = first;
        heap_positions_.find(heap_[second].key)->second = second;
    }

    void sift_up(std::size_t index) {
        while (index > 0) {
            std::size_t parent = (index - 1) / 2;
            if (heap_[parent].raw_count <= heap_[index].raw_count) {
                break;
            }
            swap_nodes(parent, index);
            index = parent;
        }
    }

    void sift_down(std::size_t index) {
        while (true) {
            std::size_t smallest = index;
            std::size_t left = index * 2 + 1;
            std::size_t right = left + 1;
            if (left < heap_.size() && heap_[left].raw_count < heap_[smallest].raw_count) {
                smallest = left;
            }
            if (right < heap_.size() && heap_[right].raw_count < heap_[smallest].raw_count) {
                smallest = right;
            }
            if (smallest == index) {
                return;
            }
            swap_nodes(index, smallest);
            index = smallest;
        }
    }

    void insert_effective(const Key& key, std::uint64_t raw_count) {
        std::size_t index = heap_.size();
        heap_.push_back({key, raw_count});
        entries_.emplace(key, EntryState{raw_count, index});
        heap_positions_.emplace(key, index);
        sift_up(index);
    }

    void remove_minimum() {
        Key removed_key = heap_.front().key;
        std::size_t last = heap_.size() - 1;
        if (last != 0) {
            swap_nodes(0, last);
        }
        heap_.pop_back();
        entries_.erase(removed_key);
        heap_positions_.erase(removed_key);
        if (!heap_.empty()) {
            sift_down(0);
        }
    }

    void clear_all() {
        heap_.clear();
        entries_.clear();
        heap_positions_.clear();
    }

    void evict_if_needed() {
        if (entries_.size() <= capacity_) {
            return;
        }

        std::uint64_t minimum = heap_.front().raw_count;
        decrement_total_ = saturated_add(decrement_total_, minimum);
        while (!heap_.empty() && heap_.front().raw_count <= minimum) {
            remove_minimum();
        }

        for (HeapNode& node : heap_) {
            node.raw_count -= minimum;
            entries_.find(node.key)->second.raw_count = node.raw_count;
        }
        for (std::size_t index = heap_.size() / 2; index > 0; --index) {
            sift_down(index - 1);
        }
        if (!heap_.empty()) {
            sift_down(0);
        }
    }

    void add_effective_count(const Key& key, std::uint64_t raw_count) {
        auto found = entries_.find(key);
        if (found == entries_.end()) {
            insert_effective(key, raw_count);
            return;
        }

        found->second.raw_count = saturated_add(found->second.raw_count, raw_count);
        HeapNode& node = heap_[found->second.heap_index];
        node.raw_count = found->second.raw_count;
        sift_down(found->second.heap_index);
    }

    void append_effective_counts(MisraGriesSummary& target) const {
        for (const HeapNode& node : heap_) {
            target.add_effective_count(node.key, node.raw_count);
        }
    }

    void prune_if_needed() {
        if (entries_.size() <= capacity_) {
            return;
        }

        std::vector<std::uint64_t> counts;
        counts.reserve(heap_.size());
        for (const HeapNode& node : heap_) {
            counts.push_back(node.raw_count);
        }

        std::nth_element(counts.begin(),
                         counts.begin() + static_cast<std::ptrdiff_t>(capacity_),
                         counts.end(), std::greater<std::uint64_t>());
        std::uint64_t prune_count = counts[capacity_];
        decrement_total_ = saturated_add(decrement_total_, prune_count);

        std::vector<HeapNode> retained;
        retained.reserve(capacity_);
        for (HeapNode& node : heap_) {
            if (node.raw_count > prune_count) {
                retained.push_back({node.key, node.raw_count - prune_count});
            }
        }

        clear_all();
        heap_ = std::move(retained);
        for (std::size_t index = 0; index < heap_.size(); ++index) {
            entries_.emplace(heap_[index].key, EntryState{heap_[index].raw_count, index});
            heap_positions_.emplace(heap_[index].key, index);
        }
        for (std::size_t index = heap_.size() / 2; index > 0; --index) {
            sift_down(index - 1);
        }
        if (!heap_.empty()) {
            sift_down(0);
        }
    }

    std::size_t capacity_;
    std::unordered_map<Key, EntryState, Hash, KeyEqual> entries_;
    std::unordered_map<Key, std::size_t, Hash, KeyEqual> heap_positions_;
    std::vector<HeapNode> heap_;
    std::uint64_t decrement_total_;
    std::uint64_t total_weight_;
};

template <typename Key, typename Hash, typename KeyEqual>
MisraGriesSummary<Key, Hash, KeyEqual>
merge_summaries(const MisraGriesSummary<Key, Hash, KeyEqual>& left,
                const MisraGriesSummary<Key, Hash, KeyEqual>& right) {
    return MisraGriesSummary<Key, Hash, KeyEqual>::merge(left, right);
}

}  // namespace heavyhitters
