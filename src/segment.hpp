#pragma once

#include "ttlstore/types.hpp"

#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace ttlstore::detail {

struct StringHash {
  using is_transparent = void;
  [[nodiscard]] std::size_t operator()(std::string_view value) const noexcept {
    return std::hash<std::string_view>{}(value);
  }
  [[nodiscard]] std::size_t operator()(const std::string& value) const noexcept {
    return std::hash<std::string_view>{}(value);
  }
  [[nodiscard]] std::size_t operator()(const char* value) const noexcept {
    return std::hash<std::string_view>{}(value);
  }
};

class SegmentData {
 public:
  SegmentData(SegmentId id, std::vector<Entry> entries);

  [[nodiscard]] SegmentId id() const noexcept { return id_; }
  [[nodiscard]] const SegmentStats& stats() const noexcept { return stats_; }
  [[nodiscard]] const std::vector<Entry>& entries() const noexcept { return entries_; }

  // Returns the highest-sequence entry for `key` inside this segment, including
  // expired entries. Expired entries must still act as a barrier for older
  // versions, otherwise an expired key could become visible again.
  [[nodiscard]] const Entry* latest(std::string_view key) const;

 private:
  void build_index() const;

  SegmentId id_;
  std::vector<Entry> entries_;
  SegmentStats stats_;
  mutable std::once_flag index_once_;
  mutable std::unordered_map<std::string, std::size_t, StringHash, std::equal_to<>>
      latest_index_;
};

struct SegmentView {
  std::shared_ptr<const SegmentData> data;
  SegmentClass segment_class{SegmentClass::Hot};
  SegmentState state{SegmentState::Sealed};
  bool has_artifact{false};

  [[nodiscard]] SegmentId id() const noexcept { return data->id(); }
  [[nodiscard]] const SegmentStats& stats() const noexcept { return data->stats(); }
};

struct Snapshot {
  std::uint64_t generation{0};
  std::vector<SegmentView> hot;
  std::vector<SegmentView> cold;
  std::vector<SegmentView> tombstones;
};

inline SegmentInfo to_info(const SegmentView& view) {
  return SegmentInfo{
      .id = view.id(),
      .segment_class = view.segment_class,
      .state = view.state,
      .stats = view.stats(),
      .has_artifact = view.has_artifact,
  };
}

}  // namespace ttlstore::detail
