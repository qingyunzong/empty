#pragma once

#include <cstddef>
#include <cstdint>

namespace hexalloc {

// AVL tree of free extents keyed by (length, offset). Provides the
// size-bucketed index of the hybrid allocator: best-fit lookup, plus
// smallest/largest extent access used by fallback eviction and
// cross-extent assembly.
class ExtentSizeTree {
 public:
  ExtentSizeTree() = default;
  ~ExtentSizeTree();
  ExtentSizeTree(const ExtentSizeTree&) = delete;
  ExtentSizeTree& operator=(const ExtentSizeTree&) = delete;

  std::size_t size() const { return size_; }
  bool empty() const { return root_ == nullptr; }

  void insert(uint64_t length, uint64_t offset);
  void erase(uint64_t length, uint64_t offset);

  // Smallest extent with length >= min_length (best-fit). Ties break on
  // the lowest offset.
  bool find_best_fit(uint64_t min_length, uint64_t& length,
                     uint64_t& offset) const;
  bool get_smallest(uint64_t& length, uint64_t& offset) const;
  bool get_largest(uint64_t& length, uint64_t& offset) const;

 private:
  struct Node {
    uint64_t length;
    uint64_t offset;
    Node* left;
    Node* right;
    int height;
    Node(uint64_t len, uint64_t off)
        : length(len), offset(off), left(nullptr), right(nullptr), height(1) {}
  };

  static bool less(uint64_t len_a, uint64_t off_a, uint64_t len_b,
                   uint64_t off_b) {
    return len_a < len_b || (len_a == len_b && off_a < off_b);
  }
  static int height_of(const Node* node) { return node ? node->height : 0; }
  static int balance_of(const Node* node) {
    return node ? height_of(node->left) - height_of(node->right) : 0;
  }
  static void update(Node* node);
  static Node* rotate_left(Node* node);
  static Node* rotate_right(Node* node);
  static Node* rebalance(Node* node);
  static Node* insert_rec(Node* node, uint64_t length, uint64_t offset);
  static Node* erase_rec(Node* node, uint64_t length, uint64_t offset);
  static Node* min_node(Node* node);
  static void destroy(Node* node);

  Node* root_ = nullptr;
  std::size_t size_ = 0;
};

}  // namespace hexalloc
