#include "segment.hpp"

#include <algorithm>
#include <stdexcept>

namespace ttlstore::detail {

SegmentData::SegmentData(SegmentId id, std::vector<Entry> entries)
    : id_(id), entries_(std::move(entries)) {
  for (const auto& entry : entries_) {
    stats_.include(entry);
  }
}

const Entry* SegmentData::latest(std::string_view key) const {
  std::call_once(index_once_, [this] { build_index(); });
  const auto it = latest_index_.find(key);
  if (it == latest_index_.end()) {
    return nullptr;
  }
  return &entries_[it->second];
}

void SegmentData::build_index() const {
  latest_index_.reserve(entries_.size());
  for (std::size_t i = 0; i < entries_.size(); ++i) {
    const auto& entry = entries_[i];
    const auto it = latest_index_.find(entry.key);
    if (it == latest_index_.end()) {
      latest_index_.emplace(entry.key, i);
    } else if (entries_[it->second].seq < entry.seq) {
      it->second = i;
    }
  }
}

}  // namespace ttlstore::detail
