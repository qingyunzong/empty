// SPDX-License-Identifier: MIT
//
// Binary radix trie (radix = 2) over fixed-width network-order bit keys.
// Instantiated once per address family: RadixTrie<32, T> for IPv4 and
// RadixTrie<128, T> for IPv6.  Every prefix length (0..BITS) can carry a
// value; longest-prefix-match walks the address bits and remembers the
// deepest terminal node.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <utility>

namespace lisp {

template <int BITS, typename Value>
class RadixTrie {
    static_assert(BITS == 32 || BITS == 128, "RadixTrie supports IPv4/IPv6 widths");

public:
    static constexpr int kBits = BITS;
    static constexpr int kKeyBytes = BITS / 8;
    using Key = std::array<uint8_t, kKeyBytes>;
    using Visitor = std::function<void(int prefix_length, const Key& key, const Value& value)>;

    RadixTrie() = default;
    RadixTrie(const RadixTrie&) = delete;
    RadixTrie& operator=(const RadixTrie&) = delete;
    RadixTrie(RadixTrie&&) noexcept = default;
    RadixTrie& operator=(RadixTrie&&) noexcept = default;

    // Inserts (or replaces) the value stored exactly at `key`/`prefix_length`.
    void insert(const Key& key, int prefix_length, Value value) {
        Node* node = &root_;
        for (int i = 0; i < prefix_length; ++i) {
            node = descend(node, bit(key, i));
        }
        if (!node->value.has_value()) {
            ++entry_count_;
        }
        node->value = std::move(value);
    }

    // Removes the value at the exact prefix and prunes empty branch nodes.
    // Returns false when no value was stored at that prefix.
    bool erase(const Key& key, int prefix_length) {
        Node* terminal = find_node(key, prefix_length);
        if (terminal == nullptr || !terminal->value.has_value()) {
            return false;
        }
        terminal->value.reset();
        --entry_count_;
        prune_path(root_, 0, key, prefix_length);
        return true;
    }

    const Value* exact_match(const Key& key, int prefix_length) const {
        const Node* node = find_node(key, prefix_length);
        if (node == nullptr || !node->value.has_value()) return nullptr;
        return &*node->value;
    }

    Value* exact_match(const Key& key, int prefix_length) {
        Node* node = find_node(key, prefix_length);
        if (node == nullptr || !node->value.has_value()) return nullptr;
        return &*node->value;
    }

    // Deepest stored prefix along the bit path of `key`.
    const Value* longest_match(const Key& key) const {
        return longest_match_if(key, [](const Value&) { return true; });
    }

    // Deepest stored prefix satisfying `predicate`.  Used by Map-Cache to skip
    // expired entries and fall back to a shorter valid covering prefix.
    template <typename Predicate>
    const Value* longest_match_if(const Key& key, Predicate predicate) const {
        const Node* node = &root_;
        const Value* best = nullptr;
        if (root_.value.has_value() && predicate(*root_.value)) {
            best = &*root_.value;  // default route / prefix length 0
        }
        for (int i = 0; i < BITS; ++i) {
            const Node* next = node->child[bit(key, i)].get();
            if (next == nullptr) break;
            node = next;
            if (node->value.has_value() && predicate(*node->value)) {
                best = &*node->value;
            }
        }
        return best;
    }

    // Visits every stored prefix.  The key buffer carries the path bits of
    // the visited node (only the first `prefix_length` bits are meaningful).
    void for_each(const Visitor& visitor) const {
        Key key{};
        walk(root_, 0, key, visitor);
    }

    size_t size() const noexcept { return entry_count_; }
    bool empty() const noexcept { return entry_count_ == 0; }

    void clear() {
        root_ = Node{};
        entry_count_ = 0;
    }

    static int bit(const Key& key, int bit_index) noexcept {
        return (key[bit_index >> 3] >> (7 - (bit_index & 7))) & 0x1;
    }

private:
    struct Node {
        std::unique_ptr<Node> child[2];
        std::optional<Value> value;
    };

    static Node* descend(Node* node, int branch) {
        if (node->child[branch] == nullptr) {
            node->child[branch] = std::make_unique<Node>();
        }
        return node->child[branch].get();
    }

    Node* find_node(const Key& key, int prefix_length) {
        Node* node = &root_;
        for (int i = 0; i < prefix_length; ++i) {
            node = node->child[bit(key, i)].get();
            if (node == nullptr) return nullptr;
        }
        return node;
    }

    const Node* find_node(const Key& key, int prefix_length) const {
        const Node* node = &root_;
        for (int i = 0; i < prefix_length; ++i) {
            node = node->child[bit(key, i)].get();
            if (node == nullptr) return nullptr;
        }
        return node;
    }

    // Bottom-up removal of branch nodes that no longer carry a value or a
    // descendant.  The terminal value has already been reset.
    void prune_path(Node& node, int level, const Key& key, int prefix_length) {
        if (level >= prefix_length) return;
        int branch = bit(key, level);
        Node* child = node.child[branch].get();
        if (child == nullptr) return;
        prune_path(*child, level + 1, key, prefix_length);
        if (!child->value.has_value() && child->child[0] == nullptr &&
            child->child[1] == nullptr) {
            node.child[branch].reset();
        }
    }

    void walk(const Node& node, int prefix_length, Key key, const Visitor& visitor) const {
        if (node.value.has_value()) {
            visitor(prefix_length, key, *node.value);
        }
        for (int branch = 0; branch < 2; ++branch) {
            const Node* child = node.child[branch].get();
            if (child == nullptr || prefix_length >= BITS) continue;
            key[prefix_length >> 3] |= static_cast<uint8_t>(branch << (7 - (prefix_length & 7)));
            walk(*child, prefix_length + 1, key, visitor);
            key[prefix_length >> 3] &=
                static_cast<uint8_t>(~(0x80u >> (prefix_length & 7)));
        }
    }

    Node root_;
    size_t entry_count_ = 0;
};

}  // namespace lisp
