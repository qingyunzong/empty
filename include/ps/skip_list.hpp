#pragma once

#include "ps/types.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <string>
#include <string_view>
#include <vector>

namespace ps {

inline constexpr int kSkipListMaxLevel = 24;

struct SkipListValue {
    Seq version_sequence = 0;
    bool deleted = false;
    std::string data;
};

using SkipListValueHandle = std::shared_ptr<const SkipListValue>;

class LockFreeSkipList {
public:
    struct Node {
        Key key;
        int level;
        std::atomic<SkipListValueHandle> value;
        std::array<std::atomic<Node*>, kSkipListMaxLevel> next;

        Node(Key node_key, int node_level, SkipListValueHandle initial_value)
            : key(node_key), level(node_level), value(std::move(initial_value)) {
            for (std::atomic<Node*>& link : next) {
                link.store(nullptr, std::memory_order_relaxed);
            }
        }
    };

    LockFreeSkipList() {
        head_ = add_node(std::make_unique<Node>(0, kSkipListMaxLevel, nullptr));
    }

    LockFreeSkipList(const LockFreeSkipList&) = delete;
    LockFreeSkipList& operator=(const LockFreeSkipList&) = delete;

    void put(Key key, Seq sequence, std::string_view value) {
        auto record = std::make_shared<SkipListValue>();
        record->version_sequence = sequence;
        record->deleted = false;
        record->data.assign(value.data(), value.size());

        while (true) {
            if (Node* existing = find_node(key)) {
                publish_value(existing, record);
                return;
            }

            std::array<Node*, kSkipListMaxLevel> predecessors{};
            locate(key, predecessors);

            const int level = random_level();
            Node* node = add_node(std::make_unique<Node>(key, level, record));

            Node* level_zero_successor = predecessors[0]->next[0].load(std::memory_order_acquire);
            if (level_zero_successor != nullptr && level_zero_successor->key == key) {
                continue;
            }
            node->next[0].store(level_zero_successor, std::memory_order_release);

            Node* expected = level_zero_successor;
            if (!predecessors[0]->next[0].compare_exchange_strong(
                    expected, node, std::memory_order_acq_rel, std::memory_order_acquire)) {
                continue;
            }

            publish_higher_links(node, key);
            return;
        }
    }

    bool erase(Key key, Seq sequence) {
        Node* node = find_node(key);
        if (node == nullptr) {
            return false;
        }
        auto tombstone = std::make_shared<SkipListValue>();
        tombstone->version_sequence = sequence;
        tombstone->deleted = true;
        publish_value(node, tombstone);
        return true;
    }

    [[nodiscard]] std::optional<std::string> get(Key key) const {
        const Node* node = find_node(key);
        if (node == nullptr) {
            return std::nullopt;
        }
        SkipListValueHandle handle = node->value.load(std::memory_order_acquire);
        if (!handle || handle->deleted) {
            return std::nullopt;
        }
        return handle->data;
    }

    [[nodiscard]] std::vector<Entry> snapshot_entries() const {
        std::vector<Entry> entries;
        for (const Node* node = head_->next[0].load(std::memory_order_acquire);
             node != nullptr;
             node = node->next[0].load(std::memory_order_acquire)) {
            SkipListValueHandle handle = node->value.load(std::memory_order_acquire);
            if (!handle || handle->deleted) {
                continue;
            }
            entries.push_back(Entry{node->key, handle->version_sequence, handle->data});
        }
        return entries;
    }

    [[nodiscard]] std::uint64_t live_count() const {
        std::uint64_t count = 0;
        for (const Node* node = head_->next[0].load(std::memory_order_acquire);
             node != nullptr;
             node = node->next[0].load(std::memory_order_acquire)) {
            SkipListValueHandle handle = node->value.load(std::memory_order_acquire);
            if (handle && !handle->deleted) {
                ++count;
            }
        }
        return count;
    }

private:
    static int random_level() {
        static thread_local std::mt19937_64 generator(
            static_cast<std::uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count()) ^
            static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(&generator)));
        std::geometric_distribution<int> distribution(0.5);
        return std::clamp(distribution(generator), 1, kSkipListMaxLevel);
    }

    Node* add_node(std::unique_ptr<Node> node) {
        std::lock_guard<std::mutex> lock(pool_mutex_);
        Node* raw = node.get();
        node_pool_.push_back(std::move(node));
        return raw;
    }

    void locate(Key key, std::array<Node*, kSkipListMaxLevel>& predecessors) const {
        Node* current = head_;
        for (int level = kSkipListMaxLevel - 1; level >= 0; --level) {
            while (true) {
                Node* next = current->next[level].load(std::memory_order_acquire);
                if (next == nullptr || next->key >= key) {
                    break;
                }
                current = next;
            }
            predecessors[level] = current;
        }
    }

    [[nodiscard]] Node* find_node(Key key) const {
        std::array<Node*, kSkipListMaxLevel> predecessors{};
        locate(key, predecessors);
        Node* candidate = predecessors[0]->next[0].load(std::memory_order_acquire);
        if (candidate != nullptr && candidate->key == key) {
            return candidate;
        }
        return nullptr;
    }

    static void publish_value(Node* node, const SkipListValueHandle& record) {
        while (true) {
            SkipListValueHandle current = node->value.load(std::memory_order_acquire);
            if (current != nullptr && current->version_sequence >= record->version_sequence) {
                return;
            }
            if (node->value.compare_exchange_weak(
                    current, record, std::memory_order_acq_rel, std::memory_order_acquire)) {
                return;
            }
        }
    }

    void publish_higher_links(Node* node, Key key) {
        for (int level = 1; level < node->level; ++level) {
            for (int attempt = 0; attempt < 16; ++attempt) {
                std::array<Node*, kSkipListMaxLevel> predecessors{};
                locate(key, predecessors);
                Node* predecessor = predecessors[level];
                Node* successor = predecessor->next[level].load(std::memory_order_acquire);

                node->next[level].store(successor, std::memory_order_release);
                Node* expected = successor;
                if (predecessor->next[level].compare_exchange_strong(
                        expected, node, std::memory_order_acq_rel, std::memory_order_acquire)) {
                    break;
                }
            }
        }
    }

    Node* head_ = nullptr;
    std::mutex pool_mutex_;
    std::vector<std::unique_ptr<Node>> node_pool_;
};

} // namespace ps
