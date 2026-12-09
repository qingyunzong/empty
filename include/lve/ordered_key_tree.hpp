#pragma once

#include <atomic>
#include <cstdint>
#include <map>
#include <memory>
#include <shared_mutex>
#include <utility>
#include <vector>

#include "lve/types.hpp"

namespace lve {

struct ValueHandle;

// Primary-key ordered tree separated from the external append-only log files.
// Map structure changes are serialized by a shared mutex; each leaf publishes
// its immutable large-value handle through an atomic pointer CAS.
class OrderedKeyTree {
public:
  struct Node {
    explicit Node(Key node_key) : key(node_key) {}

    Key key;
    std::atomic<ValueHandle*> handle{nullptr};
  };

  ValueHandle* load(Key key) const {
    std::shared_lock<std::shared_mutex> lock(mutex_);
    const auto it = nodes_.find(key);
    if (it == nodes_.end()) {
      return nullptr;
    }
    return it->second->handle.load(std::memory_order_acquire);
  }

  bool install(Key key, ValueHandle* handle) {
    std::unique_lock<std::shared_mutex> lock(mutex_);
    auto [it, inserted] = nodes_.try_emplace(key, std::make_unique<Node>(key));
    if (!inserted) {
      return false;
    }
    it->second->handle.store(handle, std::memory_order_release);
    return true;
  }

  bool compare_and_swap(Key key, ValueHandle* expected, ValueHandle* desired) {
    std::shared_lock<std::shared_mutex> lock(mutex_);
    const auto it = nodes_.find(key);
    if (it == nodes_.end()) {
      return false;
    }
    return it->second->handle.compare_exchange_strong(
        expected, desired, std::memory_order_acq_rel, std::memory_order_acquire);
  }

  template <class Function>
  void for_each(Function function) const {
    std::shared_lock<std::shared_mutex> lock(mutex_);
    for (const auto& [key, node] : nodes_) {
      function(key, node->handle.load(std::memory_order_acquire));
    }
  }

  std::vector<Key> keys() const {
    std::shared_lock<std::shared_mutex> lock(mutex_);
    std::vector<Key> result;
    result.reserve(nodes_.size());
    for (const auto& [key, node] : nodes_) {
      result.push_back(key);
    }
    return result;
  }

  std::size_t size() const {
    std::shared_lock<std::shared_mutex> lock(mutex_);
    return nodes_.size();
  }

private:
  mutable std::shared_mutex mutex_;
  std::map<Key, std::unique_ptr<Node>> nodes_;
};

}  // namespace lve
