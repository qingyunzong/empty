#pragma once

#include "atomwal/atomwal.hpp"
#include "mini_test.hpp"

#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <initializer_list>
#include <map>
#include <string>
#include <utility>
#include <vector>

namespace atomwal::test {

// Deterministic xorshift64 PRNG so every injection sweep is reproducible.
inline std::uint64_t xorshift64(std::uint64_t& state) {
  state ^= state << 13;
  state ^= state >> 7;
  state ^= state << 17;
  return state;
}

// Build a batch with `entries` keys, each carrying a value of `value_len`
// deterministic pseudo-random bytes. Every 7th entry is a Delete. Keys are
// unique across batches/entries via batch_id and entry index.
inline WriteBatch make_synth_batch(std::uint64_t batch_id, std::uint32_t entries,
                                   std::uint32_t value_len, std::uint64_t seed) {
  WriteBatch batch;
  std::uint64_t rng = seed + batch_id * 0x9E3779B97F4A7C15ull + 0xBF58476D1CE4E5B9ull;
  for (std::uint32_t i = 0; i < entries; ++i) {
    char key_buffer[64];
    std::snprintf(key_buffer, sizeof(key_buffer), "k%04llu-%04u",
                   static_cast<unsigned long long>(batch_id), i);
    const std::string key(key_buffer);
    if (i % 7 == 6) {
      batch.erase(key);
      continue;
    }
    std::string value(value_len, '\0');
    for (std::uint32_t j = 0; j < value_len; ++j) {
      value[static_cast<std::size_t>(j)] =
          static_cast<char>(xorshift64(rng) & 0xFFu);
    }
    batch.put(key, std::move(value));
  }
  return batch;
}

// Build a batch with one entry per requested value length; op pattern is
// Put except indices in delete_indices (which use Delete with empty value).
inline WriteBatch make_batch_with_lengths(
    std::uint64_t batch_id, const std::vector<std::uint32_t>& value_lengths,
    std::uint64_t seed, const std::vector<std::uint32_t>& delete_indices = {}) {
  WriteBatch batch;
  std::uint64_t rng = seed + batch_id * 0x9E3779B97F4A7C15ull + 0x94D049BB133111EBull;
  for (std::uint32_t i = 0; i < value_lengths.size(); ++i) {
    char key_buffer[64];
    std::snprintf(key_buffer, sizeof(key_buffer), "batch%02llu-key%03u",
                   static_cast<unsigned long long>(batch_id), i);
    const std::string key(key_buffer);
    bool is_delete = false;
    for (std::uint32_t di : delete_indices) {
      if (di == i) {
        is_delete = true;
        break;
      }
    }
    if (is_delete) {
      batch.erase(key);
      continue;
    }
    std::string value(value_lengths[i], '\0');
    for (std::uint32_t j = 0; j < value_lengths[i]; ++j) {
      value[static_cast<std::size_t>(j)] =
          static_cast<char>(xorshift64(rng) & 0xFFu);
    }
    batch.put(key, std::move(value));
  }
  return batch;
}

// Records every fully validated batch handed to recovery (batch boundaries
// are the atomicity unit under test).
class RecordingSink final : public BatchSink {
public:
  struct RecordedBatch {
    std::uint64_t batch_id;
    std::uint32_t entry_count;
    std::vector<Entry> entries;
  };

  bool apply_batch(std::uint64_t batch_id, const WriteBatch& batch) override {
    RecordedBatch recorded;
    recorded.batch_id = batch_id;
    recorded.entry_count = batch.entry_count();
    recorded.entries = batch.entries();
    batches.push_back(std::move(recorded));
    return true;
  }

  std::vector<RecordedBatch> batches;
};

// Fans a batch out to multiple sinks (recording + KV state) in one recovery.
class TeeSink final : public BatchSink {
public:
  explicit TeeSink(std::initializer_list<BatchSink*> sinks) : sinks_(sinks) {}
  bool apply_batch(std::uint64_t batch_id, const WriteBatch& batch) override {
    for (BatchSink* sink : sinks_) {
      if (sink == nullptr || !sink->apply_batch(batch_id, batch)) {
        return false;
      }
    }
    return true;
  }

private:
  std::vector<BatchSink*> sinks_;
};

// Apply the first `count` fixture batches directly to a fresh KvStore to form
// the oracle state that strict recovery must reproduce.
inline std::map<std::string, std::string> oracle_prefix(
    const std::vector<WriteBatch>& batches, std::size_t count) {
  KvStore reference;
  for (std::size_t i = 0; i < count && i < batches.size(); ++i) {
    AW_CHECK(reference.apply_batch(static_cast<std::uint64_t>(i + 1), batches[i]));
  }
  return reference.snapshot();
}

// Common multi-block fixture: payloads large enough to span many small
// "physical blocks" used by the injection sweeps.
inline std::vector<WriteBatch> make_block_spanning_fixture() {
  return {
      make_batch_with_lengths(1, {58, 64}, 0xA1),
      make_batch_with_lengths(2, {120, 120, 120, 120}, 0xA2),
      make_batch_with_lengths(3, {200, 200, 200, 200, 200, 200, 200, 200}, 0xA3),
      make_batch_with_lengths(4, {50, 50, 50}, 0xA4),
      make_batch_with_lengths(5, {300, 300, 300, 300, 300, 300}, 0xA5, {4}),
      make_batch_with_lengths(6, {400, 400}, 0xA6, {1}),
  };
}

// Compute [start, end) byte offsets of each record in a built good image by
// re-framing with record_size().
inline void record_offsets(const std::vector<WriteBatch>& batches,
                           std::vector<std::uint64_t>& starts,
                           std::vector<std::uint64_t>& ends) {
  starts.clear();
  ends.clear();
  std::uint64_t pos = 0;
  for (const WriteBatch& batch : batches) {
    std::uint64_t size = 0;
    AW_CHECK(record_size(batch, size));
    starts.push_back(pos);
    pos += size;
    ends.push_back(pos);
  }
}

// Unique per-test working directory under the current working directory so no
// shared /tmp is required.
inline std::string test_work_dir() {
  std::error_code ec;
  std::filesystem::path dir = std::filesystem::current_path() / "atomwal-test-tmp";
  std::filesystem::create_directories(dir, ec);
  return dir.string();
}

}  // namespace atomwal::test
