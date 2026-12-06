#pragma once

#include "bcache/bucket_table.hpp"
#include "bcache/types.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

namespace bcache {

template <typename Generation>
struct IntervalIndexRecord {
    uint64_t start_lba = 0;
    uint64_t end_lba = 0;
    BucketId bucket = kInvalidBucket;
    Generation generation = 0;
};

template <typename Generation>
class IntervalBPlusTree {
public:
    using Record = IntervalIndexRecord<Generation>;

    struct RecordComparator {
        bool operator()(const Record& left, const Record& right) const noexcept {
            if (left.start_lba != right.start_lba) {
                return left.start_lba < right.start_lba;
            }
            if (left.end_lba != right.end_lba) {
                return left.end_lba < right.end_lba;
            }
            if (left.bucket != right.bucket) {
                return left.bucket < right.bucket;
            }
            return left.generation < right.generation;
        }
    };

    explicit IntervalBPlusTree(size_t leaf_capacity = 16, size_t internal_capacity = 16)
        : leaf_capacity_(leaf_capacity), internal_capacity_(internal_capacity) {}

    void insert(const Record& record) {
        if (!root_) {
            root_ = std::make_unique<Node>(true);
        }

        std::optional<Split> split = insert_into(*root_, record);
        if (split.has_value()) {
            auto new_root = std::make_unique<Node>(false);
            new_root->separators.push_back(split->separator);
            new_root->children.push_back(std::move(root_));
            new_root->children.push_back(std::move(split->right));
            new_root->max_end = compute_max_end(*new_root);
            root_ = std::move(new_root);
        }
        ++size_;
    }

    std::vector<Record> collect() const {
        std::vector<Record> records;
        if (root_) {
            collect_node(*root_, records);
        }
        return records;
    }

    std::vector<Record> find_containing(uint64_t lba) const {
        std::vector<Record> matches;
        for (const Record& record : collect()) {
            if (record.start_lba <= lba && record.end_lba > lba) {
                matches.push_back(record);
            }
        }
        return matches;
    }

    const Record* find_valid_containing(uint64_t lba, const BucketTable<Generation>& table) const {
        if (!root_) {
            return nullptr;
        }

        const Record probe{
            lba,
            std::numeric_limits<uint64_t>::max(),
            kInvalidBucket,
            std::numeric_limits<Generation>::max()
        };
        const RecordComparator compare;
        const Node* node = root_.get();

        while (!node->leaf) {
            size_t child_index = 0;
            while (child_index < node->separators.size() &&
                   !compare(probe, node->separators[child_index])) {
                ++child_index;
            }
            node = node->children[child_index].get();
        }

        size_t low = 0;
        size_t high = node->entries.size();
        while (low < high) {
            const size_t middle = low + (high - low) / 2;
            if (compare(probe, node->entries[middle])) {
                high = middle;
            } else {
                low = middle + 1;
            }
        }

        size_t candidate_count = low;
        const Node* current = node;
        while (current != nullptr) {
            for (size_t index = candidate_count; index > 0; --index) {
                const Record& candidate = current->entries[index - 1];
                if (candidate.start_lba <= lba &&
                    candidate.end_lba > lba &&
                    table.matches(candidate.bucket, candidate.generation)) {
                    return &candidate;
                }
            }
            current = current->previous;
            candidate_count = current != nullptr ? current->entries.size() : 0;
        }
        return nullptr;
    }

    size_t gc(const BucketTable<Generation>& table) {
        std::vector<Record> all_records = collect();
        std::vector<Record> live_records;
        live_records.reserve(all_records.size());
        size_t removed = 0;

        for (const Record& record : all_records) {
            if (table.matches(record.bucket, record.generation)) {
                live_records.push_back(record);
            } else {
                ++removed;
            }
        }

        rebuild(std::move(live_records));
        return removed;
    }

    void rebuild(std::vector<Record> records) {
        root_.reset();
        size_ = 0;
        for (const Record& record : records) {
            insert(record);
        }
    }

    size_t size() const noexcept {
        return size_;
    }

    bool empty() const noexcept {
        return size_ == 0;
    }

    size_t height() const noexcept {
        return root_ ? node_height(*root_) : 0;
    }

    size_t leaf_count() const noexcept {
        return root_ ? count_leaves(*root_) : 0;
    }

private:
    struct Node {
        bool leaf;
        std::vector<Record> entries;
        std::vector<Record> separators;
        std::vector<std::unique_ptr<Node>> children;
        Node* previous = nullptr;
        Node* next = nullptr;
        uint64_t max_end = 0;

        explicit Node(bool is_leaf) : leaf(is_leaf) {}
    };

    struct Split {
        std::unique_ptr<Node> right;
        Record separator;
    };

    size_t leaf_capacity_;
    size_t internal_capacity_;
    std::unique_ptr<Node> root_;
    size_t size_ = 0;

    static uint64_t compute_max_end(const Node& node) {
        uint64_t maximum = 0;
        if (node.leaf) {
            for (const Record& record : node.entries) {
                maximum = std::max(maximum, record.end_lba);
            }
        } else {
            for (const std::unique_ptr<Node>& child : node.children) {
                maximum = std::max(maximum, child->max_end);
            }
        }
        return maximum;
    }

    static size_t node_height(const Node& node) {
        if (node.leaf) {
            return 1;
        }
        size_t maximum = 0;
        for (const std::unique_ptr<Node>& child : node.children) {
            maximum = std::max(maximum, node_height(*child));
        }
        return maximum + 1;
    }

    static size_t count_leaves(const Node& node) {
        if (node.leaf) {
            return 1;
        }
        size_t count = 0;
        for (const std::unique_ptr<Node>& child : node.children) {
            count += count_leaves(*child);
        }
        return count;
    }

    void collect_node(const Node& node, std::vector<Record>& records) const {
        if (node.leaf) {
            records.insert(records.end(), node.entries.begin(), node.entries.end());
            return;
        }
        for (const std::unique_ptr<Node>& child : node.children) {
            collect_node(*child, records);
        }
    }

    std::optional<Split> split_leaf(Node& node) {
        const size_t middle = node.entries.size() / 2;
        auto right = std::make_unique<Node>(true);
        right->entries.reserve(node.entries.size() - middle);
        for (auto it = node.entries.begin() + static_cast<std::ptrdiff_t>(middle);
             it != node.entries.end(); ++it) {
            right->entries.push_back(*it);
        }
        node.entries.resize(middle);

        right->max_end = compute_max_end(*right);
        node.max_end = compute_max_end(node);

        right->previous = &node;
        right->next = node.next;
        if (node.next != nullptr) {
            node.next->previous = right.get();
        }
        node.next = right.get();

        Record separator = right->entries.front();
        return Split{std::move(right), separator};
    }

    std::optional<Split> split_internal(Node& node) {
        const size_t middle = node.separators.size() / 2;
        const Record promoted = node.separators[middle];

        auto right = std::make_unique<Node>(false);
        right->separators.reserve(node.separators.size() - middle - 1);
        for (size_t index = middle + 1; index < node.separators.size(); ++index) {
            right->separators.push_back(node.separators[index]);
        }
        node.separators.resize(middle);

        right->children.reserve(node.children.size() - middle - 1);
        for (size_t index = middle + 1; index < node.children.size(); ++index) {
            right->children.push_back(std::move(node.children[index]));
        }
        node.children.resize(middle + 1);

        right->max_end = compute_max_end(*right);
        node.max_end = compute_max_end(node);
        return Split{std::move(right), promoted};
    }

    std::optional<Split> insert_into(Node& node, const Record& record) {
        const RecordComparator compare;

        if (node.leaf) {
            auto position = std::lower_bound(node.entries.begin(), node.entries.end(), record, compare);
            node.entries.insert(position, record);
            node.max_end = compute_max_end(node);

            if (node.entries.size() > leaf_capacity_) {
                return split_leaf(node);
            }
            return std::nullopt;
        }

        size_t child_index = 0;
        while (child_index < node.separators.size() &&
               !compare(record, node.separators[child_index])) {
            ++child_index;
        }

        std::optional<Split> child_split = insert_into(*node.children[child_index], record);
        if (child_split.has_value()) {
            node.separators.insert(
                node.separators.begin() + static_cast<std::ptrdiff_t>(child_index),
                child_split->separator);
            node.children.insert(
                node.children.begin() + static_cast<std::ptrdiff_t>(child_index + 1),
                std::move(child_split->right));
        }

        node.max_end = compute_max_end(node);
        if (node.separators.size() > internal_capacity_) {
            return split_internal(node);
        }
        return std::nullopt;
    }
};

} // namespace bcache
