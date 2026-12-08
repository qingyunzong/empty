#pragma once

#include "batch.hpp"

#include <cstdint>
#include <map>
#include <string>
#include <utility>
#include <vector>

namespace atomwal {

// State machine consumer. Recovery invokes apply_batch() ONLY for batches
// that passed the full strict validation (header CRC, payload CRC and exact
// entry decoding). A sink therefore never observes a half-recovered batch.
class BatchSink {
public:
  virtual ~BatchSink() = default;

  // Apply one complete, intact batch in log order. Returning false aborts
  // recovery before the bad tail is truncated; the log is left untouched.
  virtual bool apply_batch(std::uint64_t batch_id, const WriteBatch& batch) = 0;
};

// Minimal embedded KV state machine. Applying a batch is transactional:
// every mutated key is recorded with its previous state and rolled back if
// application fails mid-batch (e.g. allocation failure). Put/Delete replay
// is naturally idempotent, which makes repeated recovery safe.
class KvStore final : public BatchSink {
public:
  bool apply_batch(std::uint64_t batch_id, const WriteBatch& batch) override {
    struct Undo {
      bool existed;
      std::string old_value;
    };
    std::vector<std::pair<std::string, Undo>> undo;
    undo.reserve(batch.entries().size());

#if defined(__cpp_exceptions) || defined(__EXCEPTIONS)
    auto rollback = [&]() {
      for (auto it = undo.rbegin(); it != undo.rend(); ++it) {
        if (it->second.existed) {
          kv_[it->first] = std::move(it->second.old_value);
        } else {
          kv_.erase(it->first);
        }
      }
    };
#endif

#if defined(__cpp_exceptions) || defined(__EXCEPTIONS)
    try {
#endif
      for (const Entry& entry : batch.entries()) {
        if (entry.op == Op::Put) {
          auto found = kv_.find(entry.key);
          if (found == kv_.end()) {
            undo.push_back({entry.key, Undo{false, {}}});
            kv_.emplace(entry.key, entry.value);
          } else {
            undo.push_back({entry.key, Undo{true, found->second}});
            found->second = entry.value;
          }
        } else {
          auto found = kv_.find(entry.key);
          if (found != kv_.end()) {
            undo.push_back({entry.key, Undo{true, found->second}});
            kv_.erase(found);
          } else {
            undo.push_back({entry.key, Undo{false, {}}});
          }
        }
      }
#if defined(__cpp_exceptions) || defined(__EXCEPTIONS)
    } catch (...) {
      rollback();
      return false;
    }
#endif
    ++applied_batches_;
    last_batch_id_ = batch_id;
    return true;
  }

  [[nodiscard]] const std::map<std::string, std::string>& snapshot() const noexcept {
    return kv_;
  }
  [[nodiscard]] std::size_t key_count() const noexcept { return kv_.size(); }
  [[nodiscard]] std::uint64_t applied_batches() const noexcept { return applied_batches_; }
  [[nodiscard]] std::uint64_t last_batch_id() const noexcept { return last_batch_id_; }

  [[nodiscard]] bool get(const std::string& key, std::string& value) const {
    auto found = kv_.find(key);
    if (found == kv_.end()) {
      return false;
    }
    value = found->second;
    return true;
  }

  void clear() {
    kv_.clear();
    applied_batches_ = 0;
    last_batch_id_ = 0;
  }

private:
  std::map<std::string, std::string> kv_;
  std::uint64_t applied_batches_ = 0;
  std::uint64_t last_batch_id_ = 0;
};

}  // namespace atomwal
