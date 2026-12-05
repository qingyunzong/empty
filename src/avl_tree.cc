#include "hexalloc/avl_tree.h"

namespace hexalloc {

ExtentSizeTree::~ExtentSizeTree() { destroy(root_); }

void ExtentSizeTree::destroy(Node* node) {
  if (node == nullptr) {
    return;
  }
  destroy(node->left);
  destroy(node->right);
  delete node;
}

void ExtentSizeTree::update(Node* node) {
  const int hl = height_of(node->left);
  const int hr = height_of(node->right);
  node->height = 1 + (hl > hr ? hl : hr);
}

ExtentSizeTree::Node* ExtentSizeTree::rotate_left(Node* node) {
  Node* top = node->right;
  node->right = top->left;
  top->left = node;
  update(node);
  update(top);
  return top;
}

ExtentSizeTree::Node* ExtentSizeTree::rotate_right(Node* node) {
  Node* top = node->left;
  node->left = top->right;
  top->right = node;
  update(node);
  update(top);
  return top;
}

ExtentSizeTree::Node* ExtentSizeTree::rebalance(Node* node) {
  update(node);
  const int balance = balance_of(node);
  if (balance > 1) {
    if (balance_of(node->left) < 0) {
      node->left = rotate_left(node->left);
    }
    return rotate_right(node);
  }
  if (balance < -1) {
    if (balance_of(node->right) > 0) {
      node->right = rotate_right(node->right);
    }
    return rotate_left(node);
  }
  return node;
}

ExtentSizeTree::Node* ExtentSizeTree::insert_rec(Node* node, uint64_t length,
                                                 uint64_t offset) {
  if (node == nullptr) {
    return new Node(length, offset);
  }
  if (less(length, offset, node->length, node->offset)) {
    node->left = insert_rec(node->left, length, offset);
  } else {
    node->right = insert_rec(node->right, length, offset);
  }
  return rebalance(node);
}

void ExtentSizeTree::insert(uint64_t length, uint64_t offset) {
  root_ = insert_rec(root_, length, offset);
  ++size_;
}

ExtentSizeTree::Node* ExtentSizeTree::min_node(Node* node) {
  while (node->left != nullptr) {
    node = node->left;
  }
  return node;
}

ExtentSizeTree::Node* ExtentSizeTree::erase_rec(Node* node, uint64_t length,
                                                uint64_t offset) {
  if (node == nullptr) {
    return nullptr;
  }
  if (less(length, offset, node->length, node->offset)) {
    node->left = erase_rec(node->left, length, offset);
  } else if (less(node->length, node->offset, length, offset)) {
    node->right = erase_rec(node->right, length, offset);
  } else {
    if (node->left == nullptr || node->right == nullptr) {
      Node* child = node->left != nullptr ? node->left : node->right;
      delete node;
      return child;
    }
    Node* succ = min_node(node->right);
    node->length = succ->length;
    node->offset = succ->offset;
    node->right = erase_rec(node->right, succ->length, succ->offset);
  }
  return rebalance(node);
}

void ExtentSizeTree::erase(uint64_t length, uint64_t offset) {
  root_ = erase_rec(root_, length, offset);
  --size_;
}

bool ExtentSizeTree::find_best_fit(uint64_t min_length, uint64_t& length,
                                   uint64_t& offset) const {
  const Node* node = root_;
  const Node* best = nullptr;
  while (node != nullptr) {
    if (node->length >= min_length) {
      best = node;
      node = node->left;
    } else {
      node = node->right;
    }
  }
  if (best == nullptr) {
    return false;
  }
  length = best->length;
  offset = best->offset;
  return true;
}

bool ExtentSizeTree::get_smallest(uint64_t& length, uint64_t& offset) const {
  if (root_ == nullptr) {
    return false;
  }
  const Node* node = root_;
  while (node->left != nullptr) {
    node = node->left;
  }
  length = node->length;
  offset = node->offset;
  return true;
}

bool ExtentSizeTree::get_largest(uint64_t& length, uint64_t& offset) const {
  if (root_ == nullptr) {
    return false;
  }
  const Node* node = root_;
  while (node->right != nullptr) {
    node = node->right;
  }
  length = node->length;
  offset = node->offset;
  return true;
}

}  // namespace hexalloc
