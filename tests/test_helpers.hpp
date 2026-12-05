#pragma once

#include "gsb/storage_manager.hpp"

#include <cstring>
#include <chrono>
#include <fstream>
#include <vector>

namespace gsb_test_helpers {

using Clock = std::chrono::steady_clock;

inline std::uint8_t seed_byte(std::uint64_t id) {
  return static_cast<std::uint8_t>((id * 37u + 1u) & 0xFFu);
}

// Deterministic per-(iteration, pass, layer) gradient marker.
inline std::uint8_t marker_byte(int iteration, int pass, std::uint64_t id) {
  const unsigned value =
      (static_cast<unsigned>(iteration) * 131u +
       static_cast<unsigned>(pass) * 17u +
       static_cast<unsigned>(id) * 7u + 0x40u) &
      0xFFu;
  return static_cast<std::uint8_t>(value);
}

inline bool buffer_equals_fill(const gsb::storage::ShardLease& lease,
                               std::uint8_t expected) {
  const std::uint8_t* ptr = lease.data();
  if (ptr == nullptr) {
    return false;
  }
  for (std::size_t i = 0; i < lease.size(); ++i) {
    if (ptr[i] != expected) {
      return false;
    }
  }
  return true;
}

inline std::vector<std::uint8_t> read_nvme_file(const gsb::storage::StorageManager& mgr,
                                               std::uint64_t id) {
  std::ifstream input(mgr.nvme_path(id), std::ios::binary);
  std::vector<std::uint8_t> data;
  if (!input) {
    return data;
  }
  input.seekg(0, std::ios::end);
  const std::streamoff length = input.tellg();
  input.seekg(0, std::ios::beg);
  if (length < 0) {
    return data;
  }
  data.resize(static_cast<std::size_t>(length));
  input.read(reinterpret_cast<char*>(data.data()), length);
  return data;
}

struct TimeInterval {
  Clock::time_point begin;
  Clock::time_point end;
};

inline bool intervals_overlap(const TimeInterval& a, const TimeInterval& b) {
  return a.begin < b.end && b.begin < a.end;
}

inline const gsb::storage::ShardInfo* find_shard(const gsb::storage::Snapshot& snapshot,
                                                 std::uint64_t id) {
  for (const auto& info : snapshot.shards) {
    if (info.id == id) {
      return &info;
    }
  }
  return nullptr;
}

}  // namespace gsb_test_helpers
