#include "ttlstore/store.hpp"

#include "disk.hpp"
#include "segment.hpp"

#include <algorithm>
#include <condition_variable>
#include <limits>
#include <map>
#include <mutex>
#include <set>
#include <shared_mutex>
#include <stdexcept>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace ttlstore {
namespace {

[[nodiscard]] Timestamp saturating_add(Timestamp value, Timestamp delta) noexcept {
  if (delta > 0 && value > kMaxTimestamp - delta) {
    return kMaxTimestamp;
  }
  if (delta < 0 && value < kMinTimestamp - delta) {
    return kMinTimestamp;
  }
  return value + delta;
}

[[nodiscard]] std::shared_ptr<detail::Snapshot> empty_snapshot(std::uint64_t generation) {
  auto snapshot = std::make_shared<detail::Snapshot>();
  snapshot->generation = generation;
  return snapshot;
}

[[nodiscard]] bool key_in_range(std::string_view key, const ScanOptions& options) {
  if (options.lower_key && key < *options.lower_key) {
    return false;
  }
  if (options.upper_key && !(key < *options.upper_key)) {
    return false;
  }
  return true;
}

[[nodiscard]] bool timestamp_in_range(Timestamp timestamp, const ScanOptions& options) {
  if (options.min_timestamp && timestamp < *options.min_timestamp) {
    return false;
  }
  if (options.max_timestamp && timestamp > *options.max_timestamp) {
    return false;
  }
  return true;
}

[[nodiscard]] EntryView to_view(const Entry& entry) {
  return EntryView{
      .key = entry.key,
      .value = entry.value,
      .timestamp = entry.timestamp,
      .expire_at = entry.expire_at,
      .seq = entry.seq,
  };
}

}  // namespace

struct Store::Impl {
  explicit Impl(Options options);
  ~Impl();

  WriteResult put(std::string key, std::string value, std::chrono::nanoseconds ttl);
  WriteResult put_at(std::string key, std::string value, Timestamp timestamp,
                     Timestamp expire_at);
  WriteResult put_until(std::string key, std::string value, Timestamp expire_at);
  PurgeReport purge_expired(Timestamp now);
  PurgeReport purge_expired();
  MergeReport merge_segments(bool force);
  MergeReport merge_segments(Timestamp now, bool force);
  MigrateReport migrate_cold(Timestamp now);
  MigrateReport migrate_cold();
  MaintenanceReport maintain();
  MaintenanceReport maintain(Timestamp now);
  void flush();
  SegmentSnapshot snapshot() const;
  bool verify() const;

  void init_persistent(detail::RecoveredState recovered);
  [[nodiscard]] detail::ManifestData make_manifest(const detail::Snapshot& snapshot) const;
  void publish_locked(std::shared_ptr<detail::Snapshot> next);
  void retire_snapshot(std::shared_ptr<const detail::Snapshot> snapshot);
  void retire_artifact(SegmentId id);
  void seal_active_locked();
  void write_manifest_locked(const detail::Snapshot& snapshot);
  [[nodiscard]] Sequence min_live_sequence_locked(const detail::Snapshot& snapshot) const;

  [[nodiscard]] std::optional<EntryView> get_at_impl(std::string_view key, Timestamp now,
                                                     bool include_cold) const;
  [[nodiscard]] std::vector<EntryView> scan_at_impl(const ScanOptions& options,
                                                    Timestamp now) const;
  [[nodiscard]] PurgeReport purge_locked(Timestamp now);

  void reclaim_loop();
  void maintenance_loop();
  void stop_workers();
  void drain_reclaim();
  void maybe_fail(FailPoint point) const;

  Options options_;
  std::shared_ptr<Clock> clock_;

  mutable std::shared_mutex mu_;
  std::shared_ptr<detail::Snapshot> snapshot_;
  std::vector<Entry> active_entries_;
  std::unordered_map<std::string, std::size_t, detail::StringHash, std::equal_to<>>
      active_latest_;
  SegmentStats active_stats_;
  SegmentId active_id_{1};
  Sequence seq_{0};
  SegmentId next_id_{2};
  Sequence checkpoint_seq_{0};
  std::uint64_t generation_{1};

  std::unique_ptr<detail::DiskBackend> disk_;

  mutable std::mutex reclaim_mu_;
  std::vector<std::shared_ptr<const detail::Snapshot>> retired_snapshots_;
  std::vector<SegmentId> retired_artifacts_;
  bool reclaim_stop_{false};
  bool reclaim_thread_started_{false};
  std::condition_variable reclaim_cv_;
  std::thread reclaim_thread_;

  bool maintenance_stop_{false};
  bool maintenance_thread_started_{false};
  std::condition_variable maintenance_cv_;
  std::thread maintenance_thread_;
};

Store::Impl::Impl(Options options)
    : options_(std::move(options)),
      clock_(options_.clock ? options_.clock : SystemClock::instance()) {
  if (options_.active_segment_max_entries == 0) {
    throw std::invalid_argument("active_segment_max_entries must be non-zero");
  }
  if (options_.max_merge_entries < 2) {
    throw std::invalid_argument("max_merge_entries must be at least 2");
  }

  if (options_.directory) {
    disk_ = std::make_unique<detail::DiskBackend>(
        *options_.directory, options_.sync_writes, options_.failpoint);
    auto recovered = disk_->recover();
    init_persistent(std::move(recovered));
  } else {
    snapshot_ = empty_snapshot(1);
  }

  if (options_.async_reclaim) {
    reclaim_thread_started_ = true;
    reclaim_thread_ = std::thread([this] { reclaim_loop(); });
  }
  if (options_.maintenance_interval.count() > 0) {
    maintenance_thread_started_ = true;
    maintenance_thread_ = std::thread([this] { maintenance_loop(); });
  }
}

Store::Impl::~Impl() { stop_workers(); }

void Store::Impl::init_persistent(detail::RecoveredState recovered) {
  generation_ = std::max<std::uint64_t>(1, recovered.manifest.generation);
  checkpoint_seq_ = recovered.manifest.checkpoint_seq;
  seq_ = std::max(recovered.manifest.last_seq, recovered.max_wal_seq);
  next_id_ = std::max<SegmentId>(1, recovered.manifest.next_id);

  snapshot_ = empty_snapshot(generation_);
  for (const auto& info : recovered.manifest.records) {
    const auto it = recovered.segments.find(info.id);
    if (it == recovered.segments.end()) {
      throw std::runtime_error("recovered manifest references an absent segment");
    }
    detail::SegmentView view{
        .data = it->second,
        .segment_class = info.segment_class,
        .state = info.state,
        .has_artifact = true,
    };
    next_id_ = std::max(next_id_, info.id + 1);
    switch (info.segment_class) {
      case SegmentClass::Hot:
        snapshot_->hot.push_back(std::move(view));
        break;
      case SegmentClass::Cold:
        snapshot_->cold.push_back(std::move(view));
        break;
      case SegmentClass::Tombstone:
        snapshot_->tombstones.push_back(std::move(view));
        break;
    }
  }

  for (auto& entry : recovered.wal_records) {
    if (entry.seq <= checkpoint_seq_) {
      continue;
    }
    seq_ = std::max(seq_, entry.seq);
    const auto index = active_entries_.size();
    active_latest_[entry.key] = index;
    active_stats_.include(entry);
    active_entries_.push_back(std::move(entry));
  }

  active_id_ = next_id_++;
  if (!active_entries_.empty()) {
    // The replayed prefix is a fresh, unsealed active segment.
    active_stats_ = SegmentStats{};
    for (const auto& entry : active_entries_) {
      active_stats_.include(entry);
    }
  }
}

detail::ManifestData Store::Impl::make_manifest(const detail::Snapshot& snapshot) const {
  detail::ManifestData manifest;
  manifest.generation = snapshot.generation;
  manifest.last_seq = seq_;
  manifest.checkpoint_seq = checkpoint_seq_;
  manifest.next_id = next_id_;
  manifest.records.reserve(snapshot.hot.size() + snapshot.cold.size() +
                           snapshot.tombstones.size());
  const auto add = [&](const std::vector<detail::SegmentView>& views) {
    for (const auto& view : views) {
      manifest.records.push_back(detail::to_info(view));
    }
  };
  add(snapshot.hot);
  add(snapshot.cold);
  add(snapshot.tombstones);
  return manifest;
}

void Store::Impl::maybe_fail(FailPoint point) const {
  if (options_.failpoint) {
    options_.failpoint(point);
  }
}

void Store::Impl::retire_snapshot(std::shared_ptr<const detail::Snapshot> snapshot) {
  if (!snapshot) {
    return;
  }
  std::lock_guard lock(reclaim_mu_);
  retired_snapshots_.push_back(std::move(snapshot));
  reclaim_cv_.notify_one();
}

void Store::Impl::retire_artifact(SegmentId id) {
  std::lock_guard lock(reclaim_mu_);
  retired_artifacts_.push_back(id);
  reclaim_cv_.notify_one();
}

void Store::Impl::publish_locked(std::shared_ptr<detail::Snapshot> next) {
  auto previous = snapshot_;
  snapshot_ = std::move(next);
  generation_ = snapshot_->generation;
  retire_snapshot(std::move(previous));
}

void Store::Impl::write_manifest_locked(const detail::Snapshot& snapshot) {
  if (disk_) {
    disk_->write_manifest(make_manifest(snapshot));
  }
}

void Store::Impl::seal_active_locked() {
  if (active_entries_.empty()) {
    return;
  }

  auto data = std::make_shared<detail::SegmentData>(active_id_, active_entries_);
  auto next = std::make_shared<detail::Snapshot>(*snapshot_);
  next->generation = ++generation_;
  next->hot.push_back(detail::SegmentView{
      .data = data,
      .segment_class = SegmentClass::Hot,
      .state = SegmentState::Sealed,
      .has_artifact = disk_ != nullptr,
  });

  const auto previous_checkpoint = checkpoint_seq_;
  const auto previous_active_id = active_id_;
  const auto previous_next_id = next_id_;
  const auto previous_generation = next->generation - 1;
  try {
    if (disk_) {
      disk_->write_segment(*data);
    }
    checkpoint_seq_ = std::max(checkpoint_seq_, data->stats().max_seq);
    active_id_ = next_id_++;
    write_manifest_locked(*next);
    if (disk_) {
      disk_->checkpoint_wal();
    }
  } catch (...) {
    checkpoint_seq_ = previous_checkpoint;
    active_id_ = previous_active_id;
    next_id_ = previous_next_id;
    generation_ = previous_generation;
    throw;
  }

  publish_locked(std::move(next));
  active_entries_.clear();
  active_latest_.clear();
  active_stats_ = SegmentStats{};
}

Sequence Store::Impl::min_live_sequence_locked(const detail::Snapshot& snapshot) const {
  Sequence minimum = kMinSequence;
  for (const auto& view : snapshot.hot) {
    minimum = std::min(minimum, view.stats().min_seq);
  }
  for (const auto& view : snapshot.cold) {
    minimum = std::min(minimum, view.stats().min_seq);
  }
  if (!active_entries_.empty()) {
    minimum = std::min(minimum, active_stats_.min_seq);
  }
  return minimum;
}

WriteResult Store::Impl::put_at(std::string key, std::string value, Timestamp timestamp,
                                Timestamp expire_at) {
  std::unique_lock lock(mu_);
  const Sequence assigned = ++seq_;
  Entry entry{
      .key = std::move(key),
      .value = std::move(value),
      .timestamp = timestamp,
      .expire_at = expire_at,
      .seq = assigned,
  };

  if (disk_) {
    disk_->append_wal(entry);
  }

  const auto index = active_entries_.size();
  active_latest_[entry.key] = index;
  active_stats_.include(entry);
  active_entries_.push_back(std::move(entry));

  WriteResult result{
      .seq = assigned,
      .segment_id = active_id_,
      .timestamp = timestamp,
      .expire_at = expire_at,
  };

  if (active_entries_.size() >= options_.active_segment_max_entries) {
    seal_active_locked();
  }
  return result;
}

WriteResult Store::Impl::put(std::string key, std::string value,
                             std::chrono::nanoseconds ttl) {
  const Timestamp now = clock_->now();
  return put_at(std::move(key), std::move(value), now,
                saturating_add(now, ttl.count()));
}

WriteResult Store::Impl::put_until(std::string key, std::string value, Timestamp expire_at) {
  const Timestamp now = clock_->now();
  return put_at(std::move(key), std::move(value), now, expire_at);
}

std::optional<EntryView> Store::Impl::get_at_impl(std::string_view key, Timestamp now,
                                                  bool include_cold) const {
  std::shared_lock lock(mu_);
  const auto snapshot = snapshot_;

  const Entry* best = nullptr;
  const auto consider_segment = [&](const std::vector<detail::SegmentView>& views) {
    for (const auto& view : views) {
      const auto* candidate = view.data->latest(key);
      if (candidate != nullptr && (best == nullptr || candidate->seq > best->seq)) {
        best = candidate;
      }
    }
  };
  consider_segment(snapshot->hot);
  if (include_cold) {
    consider_segment(snapshot->cold);
  }

  const auto active_it = active_latest_.find(key);
  if (active_it != active_latest_.end()) {
    const auto& candidate = active_entries_[active_it->second];
    if (best == nullptr || candidate.seq > best->seq) {
      best = &candidate;
    }
  }

  Sequence tombstone_seq = 0;
  for (const auto& view : snapshot->tombstones) {
    const auto* candidate = view.data->latest(key);
    if (candidate != nullptr) {
      tombstone_seq = std::max(tombstone_seq, candidate->seq);
    }
  }

  if (best == nullptr || best->seq < tombstone_seq) {
    return std::nullopt;
  }
  if (best->expire_at <= now) {
    return std::nullopt;
  }
  return to_view(*best);
}

std::vector<EntryView> Store::Impl::scan_at_impl(const ScanOptions& options,
                                                 Timestamp now) const {
  std::shared_ptr<const detail::Snapshot> snapshot;
  std::vector<Entry> active;
  {
    std::shared_lock lock(mu_);
    snapshot = snapshot_;
    active = active_entries_;
  }

  std::unordered_map<std::string, Entry, detail::StringHash, std::equal_to<>> merged;
  merged.reserve(active.size() * 2 + 16);

  const auto insert_candidate = [&](const Entry& entry) {
    if (!key_in_range(entry.key, options) || !timestamp_in_range(entry.timestamp, options)) {
      return;
    }
    const auto it = merged.find(entry.key);
    if (it == merged.end()) {
      merged.emplace(entry.key, entry);
    } else if (it->second.seq < entry.seq) {
      it->second = entry;
    }
  };

  const auto scan_segments = [&](const std::vector<detail::SegmentView>& views) {
    for (const auto& view : views) {
      for (const auto& entry : view.data->entries()) {
        insert_candidate(entry);
      }
    }
  };
  scan_segments(snapshot->hot);
  if (options.include_cold) {
    scan_segments(snapshot->cold);
  }
  for (const auto& entry : active) {
    insert_candidate(entry);
  }

  std::unordered_map<std::string, Sequence, detail::StringHash, std::equal_to<>> blocked;
  blocked.reserve(snapshot->tombstones.size() * 8);
  for (const auto& view : snapshot->tombstones) {
    for (const auto& entry : view.data->entries()) {
      if (!key_in_range(entry.key, options)) {
        continue;
      }
      const auto it = blocked.find(entry.key);
      if (it == blocked.end()) {
        blocked.emplace(entry.key, entry.seq);
      } else {
        it->second = std::max(it->second, entry.seq);
      }
    }
  }

  std::vector<EntryView> result;
  result.reserve(merged.size());
  for (const auto& [key, entry] : merged) {
    const auto block_it = blocked.find(key);
    if (block_it != blocked.end() && block_it->second > entry.seq) {
      continue;
    }
    if (entry.expire_at <= now) {
      continue;
    }
    result.push_back(to_view(entry));
  }
  std::sort(result.begin(), result.end(),
            [](const EntryView& a, const EntryView& b) { return a.key < b.key; });
  if (options.limit != 0 && result.size() > options.limit) {
    result.resize(options.limit);
  }
  return result;
}

PurgeReport Store::Impl::purge_locked(Timestamp now) {
  PurgeReport report;
  if (active_entries_.empty()) {
    // Nothing to seal.
  } else if (active_stats_.fully_expired(now)) {
    seal_active_locked();
  }

  auto next = std::make_shared<detail::Snapshot>(*snapshot_);
  next->hot.clear();
  next->cold.clear();

  const auto collect = [&](const std::vector<detail::SegmentView>& source) {
    for (const auto& view : source) {
      if (view.stats().fully_expired(now)) {
        ++report.removed_segments;
        report.removed_entries += view.stats().entry_count;
        auto tomb = view;
        tomb.segment_class = SegmentClass::Tombstone;
        tomb.state = SegmentState::Tombstone;
        next->tombstones.push_back(std::move(tomb));
      } else {
        auto kept = view;
        if (kept.segment_class == SegmentClass::Hot) {
          next->hot.push_back(std::move(kept));
        } else {
          next->cold.push_back(std::move(kept));
        }
      }
    }
  };
  collect(snapshot_->hot);
  collect(snapshot_->cold);

  const Sequence min_live = min_live_sequence_locked(*next);
  std::vector<SegmentId> pruned_artifacts;
  pruned_artifacts.reserve(next->tombstones.size());
  auto tomb_end = std::remove_if(next->tombstones.begin(), next->tombstones.end(),
                                 [&](const detail::SegmentView& view) {
                                   if (view.stats().max_seq < min_live) {
                                     ++report.pruned_tombstones;
                                     pruned_artifacts.push_back(view.id());
                                     return true;
                                   }
                                   return false;
                                 });
  next->tombstones.erase(tomb_end, next->tombstones.end());

  if (report.removed_segments == 0 && report.pruned_tombstones == 0) {
    return report;
  }

  next->generation = ++generation_;
  write_manifest_locked(*next);
  publish_locked(std::move(next));
  for (const auto id : pruned_artifacts) {
    retire_artifact(id);
  }
  report.changed = true;
  return report;
}

PurgeReport Store::Impl::purge_expired(Timestamp now) {
  std::unique_lock lock(mu_);
  return purge_locked(now);
}

PurgeReport Store::Impl::purge_expired() {
  return purge_expired(clock_->now());
}

MigrateReport Store::Impl::migrate_cold(Timestamp now) {
  std::unique_lock lock(mu_);
  MigrateReport report;
  auto next = std::make_shared<detail::Snapshot>(*snapshot_);
  next->hot.clear();

  const Timestamp threshold = saturating_add(now, -options_.cold_after_ns);
  for (const auto& view : snapshot_->hot) {
    if (view.stats().max_timestamp <= threshold) {
      ++report.moved_segments;
      report.moved_entries += view.stats().entry_count;
      auto cold = view;
      cold.segment_class = SegmentClass::Cold;
      cold.state = SegmentState::Cold;
      next->cold.push_back(std::move(cold));
    } else {
      next->hot.push_back(std::move(view));
    }
  }

  if (report.moved_segments == 0) {
    return report;
  }

  next->generation = ++generation_;
  write_manifest_locked(*next);
  publish_locked(std::move(next));
  report.changed = true;
  return report;
}

MigrateReport Store::Impl::migrate_cold() { return migrate_cold(clock_->now()); }

namespace {

struct MergeGroup {
  SegmentClass segment_class{SegmentClass::Hot};
  std::vector<detail::SegmentView> views;
  SegmentId first_id{0};
  std::size_t entries{0};
};

[[nodiscard]] std::vector<MergeGroup> select_merge_groups(
    const detail::Snapshot& snapshot, const Options& options, bool force) {
  std::vector<MergeGroup> groups;
  const auto select_from = [&](const std::vector<detail::SegmentView>& source,
                               SegmentClass segment_class) {
    std::vector<detail::SegmentView> ordered = source;
    std::sort(ordered.begin(), ordered.end(),
              [](const detail::SegmentView& a, const detail::SegmentView& b) {
                return a.stats().min_timestamp < b.stats().min_timestamp;
              });

    std::size_t i = 0;
    while (i < ordered.size()) {
      MergeGroup group;
      group.segment_class = segment_class;
      group.first_id = ordered[i].id();
      group.views.push_back(ordered[i]);
      group.entries = ordered[i].stats().entry_count;
      Timestamp window_min = ordered[i].stats().min_timestamp;
      Timestamp window_max = ordered[i].stats().max_timestamp;

      std::size_t j = i + 1;
      while (j < ordered.size()) {
        const auto& candidate = ordered[j];
        if (group.entries + candidate.stats().entry_count > options.max_merge_entries) {
          break;
        }
        const Timestamp next_max = std::max(window_max, candidate.stats().max_timestamp);
        if (!force && next_max - window_min > options.merge_window_ns) {
          break;
        }
        group.views.push_back(candidate);
        group.entries += candidate.stats().entry_count;
        window_max = next_max;
        ++j;
      }

      if (group.views.size() >= std::max<std::size_t>(2, options.min_merge_segments)) {
        groups.push_back(std::move(group));
        i = j;
      } else {
        ++i;
      }
    }
  };

  select_from(snapshot.hot, SegmentClass::Hot);
  select_from(snapshot.cold, SegmentClass::Cold);
  return groups;
}

}  // namespace

MergeReport Store::Impl::merge_segments(Timestamp /*now*/, bool force) {
  std::shared_ptr<const detail::Snapshot> base;
  std::vector<MergeGroup> groups;
  std::vector<SegmentId> output_ids;
  {
    std::shared_lock lock(mu_);
    base = snapshot_;
    groups = select_merge_groups(*base, options_, force);
  }
  if (groups.empty()) {
    return {};
  }

  {
    std::unique_lock lock(mu_);
    output_ids.reserve(groups.size());
    for (std::size_t i = 0; i < groups.size(); ++i) {
      output_ids.push_back(next_id_++);
    }
  }

  std::vector<std::shared_ptr<detail::SegmentData>> outputs;
  outputs.reserve(groups.size());
  for (std::size_t i = 0; i < groups.size(); ++i) {
    std::vector<Entry> entries;
    std::size_t total = 0;
    for (const auto& view : groups[i].views) {
      total += view.stats().entry_count;
    }
    entries.reserve(total);
    for (const auto& view : groups[i].views) {
      entries.insert(entries.end(), view.data->entries().begin(), view.data->entries().end());
    }
    auto data = std::make_shared<detail::SegmentData>(output_ids[i], std::move(entries));
    if (disk_) {
      disk_->write_segment(*data);
    }
    outputs.push_back(std::move(data));
  }

  std::unique_lock lock(mu_);
  if (snapshot_ != base) {
    // A concurrent seal/purge/migration changed the topology while we were
    // building. The optimistic merge is abandoned; the next maintenance pass
    // can retry against the newer snapshot.
    if (disk_) {
      for (const auto& data : outputs) {
        try {
          disk_->remove_segment_artifact(data->id());
        } catch (const std::exception&) {
        }
      }
    }
    return {};
  }

  std::unordered_map<SegmentId, std::pair<std::size_t, const MergeGroup*>> group_by_id;
  for (std::size_t i = 0; i < groups.size(); ++i) {
    for (const auto& view : groups[i].views) {
      group_by_id.emplace(view.id(), std::make_pair(i, &groups[i]));
    }
  }

  auto next = std::make_shared<detail::Snapshot>(*snapshot_);
  const auto rebuild = [&](const std::vector<detail::SegmentView>& source,
                           SegmentClass segment_class, std::vector<detail::SegmentView>& out) {
    std::unordered_set<SegmentId> emitted;
    for (const auto& view : source) {
      const auto it = group_by_id.find(view.id());
      if (it == group_by_id.end()) {
        out.push_back(view);
        continue;
      }
      const auto group_index = it->second.first;
      if (!emitted.insert(it->second.second->first_id).second) {
        continue;
      }
      out.push_back(detail::SegmentView{
          .data = outputs[group_index],
          .segment_class = segment_class,
          .state = segment_class == SegmentClass::Cold ? SegmentState::Cold
                                                        : SegmentState::Sealed,
          .has_artifact = disk_ != nullptr,
      });
    }
  };

  next->hot.clear();
  next->cold.clear();
  rebuild(snapshot_->hot, SegmentClass::Hot, next->hot);
  rebuild(snapshot_->cold, SegmentClass::Cold, next->cold);
  next->generation = ++generation_;
  write_manifest_locked(*next);
  publish_locked(std::move(next));

  MergeReport report;
  for (const auto& group : groups) {
    report.input_segments += group.views.size();
    report.merged_entries += group.entries;
    for (const auto& view : group.views) {
      retire_artifact(view.id());
    }
  }
  report.output_segments = groups.size();
  report.changed = true;
  return report;
}

MergeReport Store::Impl::merge_segments(bool force) {
  return merge_segments(clock_->now(), force);
}

MaintenanceReport Store::Impl::maintain(Timestamp now) {
  MaintenanceReport report;
  report.purge = purge_expired(now);
  report.migrate = migrate_cold(now);
  report.merge = merge_segments(now, false);
  return report;
}

MaintenanceReport Store::Impl::maintain() { return maintain(clock_->now()); }

void Store::Impl::flush() {
  std::unique_lock lock(mu_);
  if (!active_entries_.empty()) {
    seal_active_locked();
  } else if (disk_) {
    write_manifest_locked(*snapshot_);
    disk_->checkpoint_wal();
  }
}

SegmentSnapshot Store::Impl::snapshot() const {
  std::shared_lock lock(mu_);
  SegmentSnapshot result;
  result.generation = snapshot_->generation;
  result.segments.reserve(snapshot_->hot.size() + snapshot_->cold.size() +
                          snapshot_->tombstones.size());
  for (const auto& view : snapshot_->hot) {
    result.segments.push_back(detail::to_info(view));
  }
  for (const auto& view : snapshot_->cold) {
    result.segments.push_back(detail::to_info(view));
  }
  for (const auto& view : snapshot_->tombstones) {
    result.segments.push_back(detail::to_info(view));
  }
  if (!active_entries_.empty()) {
    result.active = SegmentInfo{
        .id = active_id_,
        .segment_class = SegmentClass::Hot,
        .state = SegmentState::Active,
        .stats = active_stats_,
        .has_artifact = false,
    };
  }
  return result;
}

bool Store::Impl::verify() const {
  std::shared_lock lock(mu_);
  std::unordered_set<SegmentId> ids;
  const auto check = [&](const std::vector<detail::SegmentView>& views) {
    for (const auto& view : views) {
      if (!ids.insert(view.id()).second) {
        return false;
      }
      const auto& stats = view.stats();
      if (stats.empty() || stats.min_timestamp > stats.max_timestamp ||
          stats.min_seq > stats.max_seq || stats.min_expire > stats.max_expire ||
          stats.entry_count != view.data->entries().size()) {
        return false;
      }
    }
    return true;
  };
  if (!check(snapshot_->hot) || !check(snapshot_->cold) || !check(snapshot_->tombstones)) {
    return false;
  }
  if (!active_entries_.empty()) {
    SegmentStats recomputed;
    for (const auto& entry : active_entries_) {
      recomputed.include(entry);
    }
    if (recomputed.min_timestamp != active_stats_.min_timestamp ||
        recomputed.max_timestamp != active_stats_.max_timestamp ||
        recomputed.min_seq != active_stats_.min_seq ||
        recomputed.max_seq != active_stats_.max_seq ||
        recomputed.min_expire != active_stats_.min_expire ||
        recomputed.max_expire != active_stats_.max_expire ||
        recomputed.entry_count != active_stats_.entry_count ||
        recomputed.entry_count != active_entries_.size()) {
      return false;
    }
    if (!ids.insert(active_id_).second) {
      return false;
    }
  }
  return true;
}

void Store::Impl::drain_reclaim() {
  std::vector<std::shared_ptr<const detail::Snapshot>> snapshots;
  std::vector<SegmentId> artifacts;
  {
    std::lock_guard lock(reclaim_mu_);
    snapshots.swap(retired_snapshots_);
    artifacts.swap(retired_artifacts_);
  }
  for (const auto id : artifacts) {
    if (disk_) {
      try {
        disk_->remove_segment_artifact(id);
      } catch (const std::exception&) {
      }
    }
  }
  snapshots.clear();
}

void Store::Impl::reclaim_loop() {
  while (true) {
    std::vector<std::shared_ptr<const detail::Snapshot>> snapshots;
    std::vector<SegmentId> artifacts;
    {
      std::unique_lock lock(reclaim_mu_);
      reclaim_cv_.wait_for(lock, std::chrono::milliseconds(2), [&] {
        return reclaim_stop_ || !retired_snapshots_.empty() ||
               !retired_artifacts_.empty();
      });
      if (reclaim_stop_ && retired_snapshots_.empty() && retired_artifacts_.empty()) {
        return;
      }
      snapshots.swap(retired_snapshots_);
      artifacts.swap(retired_artifacts_);
    }
    for (const auto id : artifacts) {
      if (disk_) {
        try {
          disk_->remove_segment_artifact(id);
        } catch (const std::exception&) {
        }
      }
    }
    snapshots.clear();
  }
}

void Store::Impl::maintenance_loop() {
  while (true) {
    std::unique_lock lock(reclaim_mu_);
    maintenance_cv_.wait_for(lock, options_.maintenance_interval, [&] {
      return maintenance_stop_;
    });
    if (maintenance_stop_) {
      return;
    }
    lock.unlock();
    try {
      maintain(clock_->now());
    } catch (const std::exception&) {
    }
  }
}

void Store::Impl::stop_workers() {
  {
    std::lock_guard lock(reclaim_mu_);
    reclaim_stop_ = true;
    maintenance_stop_ = true;
  }
  reclaim_cv_.notify_all();
  maintenance_cv_.notify_all();
  if (reclaim_thread_.joinable()) {
    reclaim_thread_.join();
  }
  if (maintenance_thread_.joinable()) {
    maintenance_thread_.join();
  }
  drain_reclaim();
}

Store::Store(Options options) : impl_(std::make_unique<Impl>(std::move(options))) {}
Store::~Store() = default;

WriteResult Store::put(std::string key, std::string value) {
  return impl_->put(std::move(key), std::move(value),
                    std::chrono::nanoseconds(impl_->options_.default_ttl_ns));
}

WriteResult Store::put(std::string key, std::string value, std::chrono::nanoseconds ttl) {
  return impl_->put(std::move(key), std::move(value), ttl);
}

WriteResult Store::put_until(std::string key, std::string value, Timestamp expire_at) {
  return impl_->put_until(std::move(key), std::move(value), expire_at);
}

WriteResult Store::put_at(std::string key, std::string value, Timestamp timestamp,
                          Timestamp expire_at) {
  return impl_->put_at(std::move(key), std::move(value), timestamp, expire_at);
}

std::optional<EntryView> Store::get(std::string_view key) const {
  return impl_->get_at_impl(key, impl_->clock_->now(), true);
}

std::optional<EntryView> Store::get_at(std::string_view key, Timestamp now) const {
  return impl_->get_at_impl(key, now, true);
}

std::vector<EntryView> Store::scan(const ScanOptions& options) const {
  return impl_->scan_at_impl(options, impl_->clock_->now());
}

std::vector<EntryView> Store::scan_at(const ScanOptions& options, Timestamp now) const {
  return impl_->scan_at_impl(options, now);
}

PurgeReport Store::purge_expired(Timestamp now) { return impl_->purge_expired(now); }
PurgeReport Store::purge_expired() { return impl_->purge_expired(); }

MergeReport Store::merge_segments(bool force) { return impl_->merge_segments(force); }
MergeReport Store::merge_segments(Timestamp now, bool force) {
  return impl_->merge_segments(now, force);
}

MigrateReport Store::migrate_cold(Timestamp now) { return impl_->migrate_cold(now); }
MigrateReport Store::migrate_cold() { return impl_->migrate_cold(); }

MaintenanceReport Store::maintain() { return impl_->maintain(); }
MaintenanceReport Store::maintain(Timestamp now) { return impl_->maintain(now); }

void Store::flush() { impl_->flush(); }

SegmentSnapshot Store::snapshot() const { return impl_->snapshot(); }
std::uint64_t Store::generation() const {
  std::shared_lock lock(impl_->mu_);
  return impl_->snapshot_->generation;
}
Sequence Store::last_sequence() const {
  std::shared_lock lock(impl_->mu_);
  return impl_->seq_;
}

std::size_t Store::pending_reclaim() const {
  std::lock_guard lock(impl_->reclaim_mu_);
  return impl_->retired_snapshots_.size() + impl_->retired_artifacts_.size();
}

bool Store::verify() const { return impl_->verify(); }
void Store::reclaim_now() { impl_->drain_reclaim(); }

}  // namespace ttlstore
