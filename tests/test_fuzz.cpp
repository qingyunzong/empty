#include <algorithm>
#include <memory>
#include <random>
#include <string>
#include <utility>
#include <vector>

#include "test_util.h"

using namespace wbwi;
using namespace wbwi_test;



using KV = std::pair<std::string, std::string>;

// Reference model: replay the exact same operation stream on a sorted map and
// compare every observable behavior against the library implementation.
class ReferenceModel {
 public:
  explicit ReferenceModel(bool overwrite_key)
      : overwrite_key_(overwrite_key) {}

  struct KeyState {
    bool present = false;
    bool tombstone = false;
    bool merge_only = false;  // no concrete Put base; folds onto baseline
    bool saw_tombstone = false;  // a tombstone appeared earlier in the chain
    std::string value;  // empty when tombstone or absent
  };

  void Put(const std::string& key, std::string value) {
    CaptureFirstTouch(key);
    KeyState& state = live_[key];
    state.present = true;
    state.tombstone = false;
    state.merge_only = false;
    state.saw_tombstone = false;
    state.value = std::move(value);
  }
  void Delete(const std::string& key) {
    CaptureFirstTouch(key);
    KeyState& state = live_[key];
    state.present = true;
    state.tombstone = true;
    state.merge_only = false;
    state.saw_tombstone = true;
    state.value.clear();
  }
  void SingleDelete(const std::string& key) { Delete(key); }
  void Merge(const std::string& key, const std::string& operand) {
    CaptureFirstTouch(key);
    KeyState& state = live_[key];
    bool was_merge_only = state.merge_only;
    uint64_t base = 0;
    bool has_live_batch_value =
        state.present && !state.tombstone && !state.value.empty();
    if (has_live_batch_value) {
      base = std::stoull(state.value);
    }
    state.present = true;
    state.value = std::to_string(base + std::stoull(operand));
    state.tombstone = false;
    // Stays merge-only until a Put supplies a concrete in-batch base.
    state.merge_only = was_merge_only || !has_live_batch_value;
  }

  void SetSavePoint() {
    save_points_.emplace_back();
  }
  void RollbackToSavePoint() {
    SavePoint target = std::move(save_points_.back());
    save_points_.pop_back();
    for (const auto& touched : target.first_state) {
      if (!touched.second.present) {
        live_.erase(touched.first);  // no ghost keys
      } else {
        live_[touched.first] = touched.second;
      }
    }
  }
  void PopSavePoint() {
    if (save_points_.empty()) {
      return;
    }
    SavePoint inner = std::move(save_points_.back());
    save_points_.pop_back();
    if (!save_points_.empty()) {
      SavePoint& outer = save_points_.back();
      for (auto& item : inner.first_state) {
        outer.first_state.emplace(std::move(item.first), item.second);
      }
    }
  }
  void Clear() {
    live_.clear();
    save_points_.clear();
  }

  // Expected merged view against a fixed baseline store.
  std::vector<KV> ExpectedView(const SortedMapStore::Map& baseline) const {
    std::vector<KV> out;
    auto base_it = baseline.begin();
    auto batch_it = live_.begin();
    while (base_it != baseline.end() || batch_it != live_.end()) {
      bool take_batch;
      if (batch_it == live_.end()) {
        take_batch = false;
      } else if (base_it == baseline.end()) {
        take_batch = true;
      } else {
        take_batch = batch_it->first <= base_it->first;
      }
      if (take_batch) {
        const KeyState& ks = batch_it->second;
        if (!ks.tombstone && ks.merge_only) {
          // Fold the accumulated merge-only value onto the baseline if one
          // exists; a tombstone earlier in the chain already masked it.
          auto base_found = baseline.find(batch_it->first);
          if (base_found != baseline.end() && !ks.saw_tombstone) {
            uint64_t sum = std::stoull(base_found->second) +
                           std::stoull(ks.value);
            out.emplace_back(batch_it->first, std::to_string(sum));
          } else {
            out.emplace_back(batch_it->first, ks.value);
          }
        } else if (!ks.tombstone) {
          out.emplace_back(batch_it->first, ks.value);
        }
        ++batch_it;
      } else {
        if (live_.find(base_it->first) == live_.end()) {
          out.emplace_back(base_it->first, base_it->second);
        }
        ++base_it;
      }
    }
    return out;
  }

  bool OverwriteKey() const { return overwrite_key_; }

 private:
  struct SavePoint {
    std::map<std::string, KeyState, std::less<>> first_state;
  };

  void CaptureFirstTouch(const std::string& key) {
    if (save_points_.empty()) {
      return;
    }
    auto it = live_.find(key);
    KeyState before;
    if (it != live_.end()) {
      before = it->second;
    }
    save_points_.back().first_state.emplace(key, before);
  }

  bool overwrite_key_;
  std::map<std::string, KeyState, std::less<>> live_;
  std::vector<SavePoint> save_points_;
};

std::vector<KV> Drain(Iterator* it, bool forward) {
  std::vector<KV> out;
  if (forward) {
    for (it->SeekToFirst(); it->Valid(); it->Next()) {
      out.emplace_back(std::string(it->key()), std::string(it->value()));
    }
  } else {
    for (it->SeekToLast(); it->Valid(); it->Prev()) {
      out.emplace_back(std::string(it->key()), std::string(it->value()));
    }
  }
  return out;
}

void VerifyView(const WriteBatchWithIndex& batch,
                const SortedMapStore& db,
                const ReferenceModel& ref) {
  std::vector<KV> expected = ref.ExpectedView(db.data());
  auto it = batch.NewIteratorWithBase(db.NewIterator());

  std::vector<KV> forward = Drain(it.get(), true);
  CHECK(forward == expected);
  std::vector<KV> reverse = Drain(it.get(), false);
  std::reverse(reverse.begin(), reverse.end());
  CHECK(reverse == expected);

  // Every Seek / SeekForPrev must land exactly where the reference does.
  std::vector<std::string> probes;
  for (const auto& kv : expected) {
    probes.push_back(kv.first);
  }
  probes.emplace_back("aaa");
  probes.emplace_back("zzz");
  probes.emplace_back("key05");
  for (const std::string& probe : probes) {
    it->Seek(probe);
    auto expected_it =
        std::lower_bound(expected.begin(), expected.end(), KV{probe, ""},
                         [](const KV& item, const KV& target) {
                           return item.first < target.first;
                         });
    if (expected_it == expected.end()) {
      CHECK(!it->Valid());
    } else {
      CHECK(it->Valid());
      CHECK_EQ(std::string(it->key()), expected_it->first);
      CHECK_EQ(std::string(it->value()), expected_it->second);
    }

    it->SeekForPrev(probe);
    auto expected_prev = std::upper_bound(
        expected.begin(), expected.end(), KV{probe, ""},
        [](const KV& target, const KV& item) {
          return target.first < item.first;
        });
    if (expected_prev == expected.begin()) {
      CHECK(!it->Valid());
    } else {
      --expected_prev;
      CHECK(it->Valid());
      CHECK_EQ(std::string(it->key()), expected_prev->first);
      CHECK_EQ(std::string(it->value()), expected_prev->second);
    }
  }

  // Point lookups for every baseline + batch key.
  std::vector<std::string> all_keys;
  for (const auto& kv : db.data()) {
    all_keys.push_back(kv.first);
  }
  for (const auto& kv : ref.ExpectedView(db.data())) {
    all_keys.push_back(kv.first);
  }
  for (const std::string& key : all_keys) {
    auto expected_it = std::find_if(
        expected.begin(), expected.end(),
        [&](const KV& kv) { return kv.first == key; });
    std::string value;
    Status status = batch.GetFromBatchAndDB(db, key, &value);
    if (expected_it == expected.end()) {
      CHECK(status.IsNotFound());
    } else {
      CHECK(status.ok());
      CHECK_EQ(value, expected_it->second);
    }
  }
}

void RunFuzz(bool overwrite_key, uint32_t seed) {
  std::mt19937 rng(seed);
  std::uniform_int_distribution<int> op_dist(0, 5);
  std::uniform_int_distribution<int> key_dist(0, 11);
  std::uniform_int_distribution<int> value_dist(1, 9);

  SortedMapStore db;
  for (int i = 0; i < 8; ++i) {
    db.Put("key" + std::to_string(i), std::to_string(100 * i));
  }

  WriteBatchWithIndex batch(UInt64AddOperator(), overwrite_key);
  ReferenceModel ref(overwrite_key);

  for (int step = 0; step < 4000; ++step) {
    int op = op_dist(rng);
    std::string key = "key" + std::to_string(key_dist(rng));
    switch (op) {
      case 0: {
        std::string value = std::to_string(value_dist(rng));
        CHECK(batch.Put(key, value).ok());
        ref.Put(key, value);
        break;
      }
      case 1:
        CHECK(batch.Delete(key).ok());
        ref.Delete(key);
        break;
      case 2:
        CHECK(batch.SingleDelete(key).ok());
        ref.SingleDelete(key);
        break;
      case 3: {
        std::string value = std::to_string(value_dist(rng));
        CHECK(batch.Merge(key, value).ok());
        ref.Merge(key, value);
        break;
      }
      case 4:
        batch.SetSavePoint();
        ref.SetSavePoint();
        break;
      case 5:
        if (batch.HasSavePoint()) {
          if ((rng() & 1U) == 0U) {
            CHECK(batch.RollbackToSavePoint().ok());
            ref.RollbackToSavePoint();
          } else {
            CHECK(batch.PopSavePoint().ok());
            ref.PopSavePoint();
          }
        }
        break;
      default:
        break;
    }
    if (step % 128 == 0) {
      VerifyView(batch, db, ref);
    }
  }
  VerifyView(batch, db, ref);
  if (batch.HasSavePoint()) {
    while (batch.HasSavePoint()) {
      CHECK(batch.RollbackToSavePoint().ok());
    }
  }
}

void TestFuzzHistoryMode() { RunFuzz(false, 20261206U); }
void TestFuzzOverwriteMode() { RunFuzz(true, 20261207U); }

void TestFuzzSavePointReplay() {
  // Deterministic deep-nesting scenario: repeatedly roll back and confirm the
  // serialized buffer and index stay consistent with fresh replay.
  WriteBatchWithIndex batch(UInt64AddOperator());
  CHECK(batch.Put("k", "1").ok());
  for (int round = 0; round < 20; ++round) {
    batch.SetSavePoint();
    CHECK(batch.Merge("k", "1").ok());
    CHECK(batch.Put("other" + std::to_string(round), "x").ok());
    CHECK(batch.Delete("gone").ok());
    if ((round % 2) == 0) {
      CHECK(batch.RollbackToSavePoint().ok());
    } else {
      CHECK(batch.PopSavePoint().ok());
    }
  }
  SortedMapStore db;
  std::string value;
  CHECK(batch.GetFromBatchAndDB(db, "k", &value).ok());
  // Rounds with PopSavePoint retained their merge (10 retained merges).
  CHECK_EQ(value, std::string("11"));
  // PopSavePoint keeps the buffered records; the last even round rolled back
  // while odd rounds retained every write including the "gone" tombstone.
  auto gone = batch.GetFromBatch("gone", nullptr);
  CHECK(gone == WriteBatchWithIndex::ReadResult::kTombstone ||
        gone == WriteBatchWithIndex::ReadResult::kNotFound);
}



std::vector<std::pair<std::string, TestFn>> FuzzTests() {
  return {
      {"FuzzHistoryMode", TestFuzzHistoryMode},
      {"FuzzOverwriteMode", TestFuzzOverwriteMode},
      {"FuzzSavePointReplay", TestFuzzSavePointReplay},
  };
}
