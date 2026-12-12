#include "metric_downsample/metric_store.hpp"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "archive_log.hpp"
#include "crash_hook.hpp"
#include "file_util.hpp"
#include "metric_catalog.hpp"
#include "raw_segment.hpp"
#include "rollup_aggregator.hpp"
#include "rollup_file.hpp"

namespace metric_downsample {

namespace fs = std::filesystem;

class MetricStore::Impl {
 public:
  void initialize(const StoreConfig& config) {
    config_ = config;
    if (config_.data_dir.empty()) {
      throw std::invalid_argument("StoreConfig::data_dir must not be empty");
    }
    if (config_.tier_durations_ns.empty()) {
      throw std::invalid_argument("at least one downsample tier is required");
    }
    std::sort(config_.tier_durations_ns.begin(),
              config_.tier_durations_ns.end());
    config_.tier_durations_ns.erase(
        std::unique(config_.tier_durations_ns.begin(),
                    config_.tier_durations_ns.end()),
        config_.tier_durations_ns.end());
    for (std::int64_t duration : config_.tier_durations_ns) {
      if (duration <= 0) {
        throw std::invalid_argument("downsample tier durations must be positive");
      }
    }
    if (config_.raw_segment_bytes < format::kRawFrameSize) {
      config_.raw_segment_bytes = format::kRawFrameSize;
    }

    root_ = config_.data_dir;
    raw_dir_ = root_ / "raw";
    rollup_dir_ = root_ / "rollup";
    meta_dir_ = root_ / "meta";
    fs::create_directories(raw_dir_);
    fs::create_directories(rollup_dir_);
    fs::create_directories(meta_dir_);

    catalog_ = std::make_unique<MetricCatalog>(meta_dir_ / "metrics.log");
    archive_log_ = std::make_unique<ArchiveLog>(meta_dir_ / "archive.log");
    const std::vector<ArchiveCommit> commits = archive_log_->recover();
    recover_state(commits);

    if (config_.background_archive) {
      start_background();
    }
  }

  bool write(std::string_view metric, std::int64_t timestamp_ns,
             double value) {
    if (closed_.load(std::memory_order_acquire)) return false;
    try {
      const std::uint64_t metric_id = catalog_->get_or_create_id(metric);
      const std::uint64_t sequence =
          next_sequence_.fetch_add(1, std::memory_order_relaxed);
      const format::RawPayload payload{sequence, metric_id, timestamp_ns,
                                       value};

      std::lock_guard<std::mutex> write_lock(write_mutex_);
      std::shared_ptr<RawSegment> segment = current_raw_;
      if (segment->committed_bytes() + format::kRawFrameSize >
          config_.raw_segment_bytes) {
        rotate_current_locked();
        segment = current_raw_;
      }
      segment->append(payload);
      write_count_.fetch_add(1, std::memory_order_relaxed);
      return true;
    } catch (const std::exception&) {
      write_failure_count_.fetch_add(1, std::memory_order_relaxed);
      return false;
    }
  }

  std::vector<Aggregate> query(std::string_view metric,
                               std::int64_t start_ns,
                               std::int64_t end_ns,
                               std::int64_t bucket_ns) const {
    if (metric.empty() || bucket_ns <= 0 || end_ns <= start_ns) return {};

    std::uint64_t metric_id = 0;
    if (!catalog_->try_get_id(metric, metric_id)) return {};

    std::vector<std::shared_ptr<RollupFile>> rollup_snapshot;
    std::vector<std::shared_ptr<RawSegment>> raw_snapshot;
    {
      std::shared_lock<std::shared_mutex> state_lock(state_mutex_);
      rollup_snapshot = rollup_files_;
      raw_snapshot.reserve(raw_segments_.size());
      for (const auto& [segment_id, segment] : raw_segments_) {
        (void)segment_id;
        if (!segment->archived) raw_snapshot.push_back(segment);
      }
    }

    const std::int64_t tier_ns =
        select_rollup_tier(bucket_ns, rollup_snapshot);
    std::unordered_map<std::int64_t, RollupAccumulator> buckets;

    if (tier_ns != 0) {
      for (const auto& file : rollup_snapshot) {
        if (file->granularity_ns != tier_ns) continue;
        for (const format::RollupRecord& record : file->records) {
          if (record.metric_id != metric_id) continue;
          const std::int64_t bucket_start =
              floor_bucket(record.bucket_start_ns, bucket_ns);
          if (bucket_start < start_ns || bucket_start >= end_ns) continue;
          add_rollup_record(buckets[bucket_start], record);
        }
      }
    }

    for (const auto& segment : raw_snapshot) {
      segment->for_each_record(
          [&](const format::RawPayload& point) {
            if (point.metric_id != metric_id) return;
            if (point.timestamp_ns < start_ns ||
                point.timestamp_ns >= end_ns) {
              return;
            }
            const std::int64_t bucket_start =
                floor_bucket(point.timestamp_ns, bucket_ns);
            add_raw_point(buckets[bucket_start], point.timestamp_ns,
                          point.value);
          });
    }

    std::vector<Aggregate> result;
    result.reserve(buckets.size());
    for (const auto& [bucket_start, accumulator] : buckets) {
      if (!accumulator.has_value || accumulator.count == 0) continue;
      Aggregate aggregate;
      aggregate.metric = std::string(metric);
      aggregate.bucket_start_ns = bucket_start;
      aggregate.bucket_end_ns = bucket_start + bucket_ns;
      aggregate.count = accumulator.count;
      aggregate.sum = accumulator.sum;
      aggregate.min = accumulator.min;
      aggregate.max = accumulator.max;
      aggregate.last = accumulator.last;
      aggregate.last_timestamp_ns = accumulator.last_timestamp_ns;
      result.push_back(std::move(aggregate));
    }
    std::sort(result.begin(), result.end(),
              [](const Aggregate& left, const Aggregate& right) {
                return left.bucket_start_ns < right.bucket_start_ns;
              });
    return result;
  }

  void archive_and_cleanup() {
    if (closed_.load(std::memory_order_acquire)) {
      throw std::runtime_error("metric store is closed");
    }
    {
      std::lock_guard<std::mutex> write_lock(write_mutex_);
      rotate_current_locked();
    }
    run_archive();
  }

  void wait_for_background_archive() {
    std::lock_guard<std::mutex> archive_lock(archive_job_mutex_);
  }

  void sync() {
    catalog_->sync();
    archive_log_->sync();
    std::vector<std::shared_ptr<RawSegment>> segments;
    {
      std::shared_lock<std::shared_mutex> state_lock(state_mutex_);
      segments.reserve(raw_segments_.size());
      for (const auto& [id, segment] : raw_segments_) {
        (void)id;
        segments.push_back(segment);
      }
    }
    for (const auto& segment : segments) {
      file_util::fsync_fd(segment->fd());
    }
    file_util::fsync_directory(raw_dir_);
  }

  StoreStats stats() const {
    StoreStats result;
    result.write_count = write_count_.load(std::memory_order_relaxed);
    result.write_failure_count =
        write_failure_count_.load(std::memory_order_relaxed);
    result.archive_job_count =
        archive_job_count_.load(std::memory_order_relaxed);
    result.archived_segment_count =
        archived_segment_count_.load(std::memory_order_relaxed);
    result.archived_point_count =
        archived_point_count_.load(std::memory_order_relaxed);

    std::shared_lock<std::shared_mutex> state_lock(state_mutex_);
    result.raw_segment_count = static_cast<std::uint64_t>(raw_segments_.size());
    result.rollup_file_count =
        static_cast<std::uint64_t>(rollup_files_.size());
    for (const auto& [id, segment] : raw_segments_) {
      (void)id;
      if (!segment->archived) {
        result.live_raw_bytes += segment->committed_bytes();
        result.raw_points_in_live_segments += segment->point_count();
      }
    }
    for (const auto& file : rollup_files_) {
      result.rollup_record_count += file->records.size();
      result.rollup_bytes += file->disk_bytes;
    }
    return result;
  }

  void close() {
    if (closed_.exchange(true, std::memory_order_acq_rel)) return;
    background_stop_.store(true, std::memory_order_release);
    background_cv_.notify_all();
    if (background_thread_.joinable()) {
      background_thread_.join();
    }

    cleanup_archived_segments();
    try {
      catalog_->sync();
      archive_log_->sync();
    } catch (const std::exception&) {
    }

    std::unique_lock<std::shared_mutex> state_lock(state_mutex_);
    raw_segments_.clear();
    rollup_files_.clear();
    current_raw_.reset();
  }

 private:
  StoreConfig config_;
  fs::path root_;
  fs::path raw_dir_;
  fs::path rollup_dir_;
  fs::path meta_dir_;

  std::unique_ptr<MetricCatalog> catalog_;
  std::unique_ptr<ArchiveLog> archive_log_;

  mutable std::shared_mutex state_mutex_;
  std::unordered_map<std::uint64_t, std::shared_ptr<RawSegment>>
      raw_segments_;
  std::vector<std::shared_ptr<RollupFile>> rollup_files_;

  std::mutex write_mutex_;
  std::shared_ptr<RawSegment> current_raw_;
  std::atomic<std::uint64_t> current_segment_id_{0};
  std::atomic<std::uint64_t> next_raw_segment_id_{1};
  std::atomic<std::uint64_t> next_job_id_{1};
  std::atomic<std::uint64_t> next_sequence_{1};

  std::mutex archive_job_mutex_;
  std::mutex background_mutex_;
  std::condition_variable background_cv_;
  std::thread background_thread_;
  std::atomic<bool> background_stop_{false};
  std::atomic<bool> closed_{false};

  std::atomic<std::uint64_t> write_count_{0};
  std::atomic<std::uint64_t> write_failure_count_{0};
  std::atomic<std::uint64_t> archive_job_count_{0};
  std::atomic<std::uint64_t> archived_segment_count_{0};
  std::atomic<std::uint64_t> archived_point_count_{0};
  std::atomic<std::uint64_t> background_error_count_{0};

  void recover_state(const std::vector<ArchiveCommit>& commits) {
    std::uint64_t max_raw_segment_id = 0;
    std::uint64_t max_sequence = 0;

    for (const fs::directory_entry& entry : fs::directory_iterator(raw_dir_)) {
      if (!entry.is_regular_file()) continue;
      std::uint64_t segment_id = 0;
      if (!parse_raw_segment_filename(entry.path().filename().string(),
                                      segment_id)) {
        continue;
      }
      auto segment = RawSegment::open_existing(segment_id, entry.path());
      segment->recover_tail();
      raw_segments_.emplace(segment_id, segment);
      max_raw_segment_id = std::max(max_raw_segment_id, segment_id);
      max_sequence = std::max(max_sequence, segment->last_sequence());
    }

    std::unordered_set<std::string> referenced_rollup_paths;
    std::uint64_t max_job_id = 0;
    for (const ArchiveCommit& commit : commits) {
      max_job_id = std::max(max_job_id, commit.job_id);
      for (const RollupFileRef& ref : commit.rollups) {
        referenced_rollup_paths.insert(ref.relative_path);
        auto file = RollupFile::load(root_ / ref.relative_path);
        if (file->granularity_ns != ref.granularity_ns ||
            file->disk_bytes != ref.size) {
          throw std::runtime_error(
              "committed rollup metadata mismatch: " + ref.relative_path);
        }
        rollup_files_.push_back(std::move(file));
      }

      for (const SourceSegmentRef& source : commit.segments) {
        max_raw_segment_id = std::max(max_raw_segment_id, source.segment_id);
        auto found = raw_segments_.find(source.segment_id);
        if (found != raw_segments_.end()) {
          found->second->archived = true;
          file_util::remove_if_exists(found->second->path());
          raw_segments_.erase(found);
        }
        archived_segment_count_.fetch_add(1, std::memory_order_relaxed);
        archived_point_count_.fetch_add(source.point_count,
                                        std::memory_order_relaxed);
      }
      archive_job_count_.fetch_add(1, std::memory_order_relaxed);
    }

    remove_unreferenced_rollups(referenced_rollup_paths);

    next_job_id_.store(max_job_id + 1, std::memory_order_release);
    next_sequence_.store(max_sequence + 1, std::memory_order_release);

    std::shared_ptr<RawSegment> active_segment;
    if (max_raw_segment_id != 0) {
      auto found = raw_segments_.find(max_raw_segment_id);
      if (found != raw_segments_.end() && !found->second->archived) {
        active_segment = found->second;
      }
    }
    if (!active_segment) {
      const std::uint64_t new_id = max_raw_segment_id + 1;
      active_segment = RawSegment::create_new(new_id, raw_dir_);
      raw_segments_.emplace(new_id, active_segment);
      max_raw_segment_id = new_id;
    }

    current_raw_ = std::move(active_segment);
    current_segment_id_.store(current_raw_->id(), std::memory_order_release);
    next_raw_segment_id_.store(current_raw_->id() + 1,
                               std::memory_order_release);
  }

  void remove_unreferenced_rollups(
      const std::unordered_set<std::string>& referenced_paths) {
    if (!fs::exists(rollup_dir_)) return;
    for (const fs::directory_entry& entry :
         fs::recursive_directory_iterator(rollup_dir_)) {
      if (!entry.is_regular_file()) continue;
      const fs::path path = entry.path();
      const std::string filename = path.filename().string();
      if (filename.ends_with(".tmp")) {
        file_util::remove_if_exists(path);
        continue;
      }
      if (path.extension() == ".rdb") {
        const std::string relative_path =
            fs::relative(path, root_).generic_string();
        if (!referenced_paths.count(relative_path)) {
          file_util::remove_if_exists(path);
        }
      }
    }
  }

  void start_background() {
    background_stop_.store(false, std::memory_order_release);
    background_thread_ = std::thread([this] { background_loop(); });
  }

  void background_loop() {
    while (!background_stop_.load(std::memory_order_acquire)) {
      try {
        run_archive();
      } catch (const std::exception&) {
        background_error_count_.fetch_add(1, std::memory_order_relaxed);
      }

      std::unique_lock<std::mutex> wait_lock(background_mutex_);
      background_cv_.wait_for(
          wait_lock, config_.archive_interval,
          [this] { return background_stop_.load(std::memory_order_acquire); });
    }
  }

  void rotate_current_locked() {
    const std::uint64_t new_id =
        next_raw_segment_id_.fetch_add(1, std::memory_order_acq_rel);
    auto segment = RawSegment::create_new(new_id, raw_dir_);
    {
      std::unique_lock<std::shared_mutex> state_lock(state_mutex_);
      raw_segments_.emplace(new_id, segment);
    }
    current_raw_ = std::move(segment);
    current_segment_id_.store(current_raw_->id(), std::memory_order_release);
  }

  void run_archive() {
    std::lock_guard<std::mutex> archive_lock(archive_job_mutex_);
    if (closed_.load(std::memory_order_acquire)) return;

    std::vector<std::shared_ptr<RawSegment>> candidates;
    {
      std::shared_lock<std::shared_mutex> state_lock(state_mutex_);
      const std::uint64_t active_id =
          current_segment_id_.load(std::memory_order_acquire);
      for (const auto& [segment_id, segment] : raw_segments_) {
        if (segment_id != active_id && !segment->archived) {
          candidates.push_back(segment);
        }
      }
    }
    if (candidates.empty()) return;

    std::sort(candidates.begin(), candidates.end(),
              [](const auto& left, const auto& right) {
                return left->id() < right->id();
              });

    const std::vector<std::int64_t>& tiers = config_.tier_durations_ns;
    std::vector<RollupMap> tier_maps(tiers.size());
    std::uint64_t source_point_count = 0;
    for (const auto& segment : candidates) {
      source_point_count += segment->point_count();
      segment->for_each_record(
          [&](const format::RawPayload& point) {
            for (std::size_t tier_index = 0; tier_index < tiers.size();
                 ++tier_index) {
              const std::int64_t bucket_start =
                  floor_bucket(point.timestamp_ns, tiers[tier_index]);
              const RollupKey key{point.metric_id, bucket_start};
              add_raw_point(tier_maps[tier_index][key], point.timestamp_ns,
                             point.value);
            }
          });
    }

    const std::uint64_t job_id =
        next_job_id_.fetch_add(1, std::memory_order_acq_rel);
    ArchiveCommit commit;
    commit.job_id = job_id;
    commit.committed_at_ns = static_cast<std::int64_t>(
        std::chrono::system_clock::now().time_since_epoch().count());

    std::vector<std::shared_ptr<RollupFile>> new_files;
    new_files.reserve(tiers.size());
    for (std::size_t tier_index = 0; tier_index < tiers.size(); ++tier_index) {
      std::vector<format::RollupRecord> records;
      records.reserve(tier_maps[tier_index].size());
      std::uint64_t tier_point_count = 0;
      for (const auto& [key, accumulator] : tier_maps[tier_index]) {
        records.push_back(make_rollup_record(key, accumulator));
        tier_point_count += accumulator.count;
      }
      if (tier_point_count != source_point_count) {
        throw std::runtime_error("rollup source count verification failed");
      }
      std::sort(records.begin(), records.end(),
                [](const format::RollupRecord& left,
                   const format::RollupRecord& right) {
                  if (left.metric_id != right.metric_id) {
                    return left.metric_id < right.metric_id;
                  }
                  return left.bucket_start_ns < right.bucket_start_ns;
                });

      auto file = RollupFile::write_new(rollup_dir_, job_id,
                                        tiers[tier_index], std::move(records));
      new_files.push_back(file);

      RollupFileRef file_ref;
      file_ref.granularity_ns = tiers[tier_index];
      file_ref.size = file->disk_bytes;
      file_ref.relative_path =
          fs::relative(file->path, root_).generic_string();
      commit.rollups.push_back(std::move(file_ref));
    }

    for (const auto& segment : candidates) {
      commit.segments.push_back(SourceSegmentRef{
          segment->id(), segment->point_count(),
          segment->committed_bytes()});
    }

    archive_log_->append(commit);
    test_support::crash_point("after_commit");

    {
      std::unique_lock<std::shared_mutex> state_lock(state_mutex_);
      for (const auto& file : new_files) {
        rollup_files_.push_back(file);
      }
      for (const auto& segment : candidates) {
        segment->archived = true;
      }
    }

    archive_job_count_.fetch_add(1, std::memory_order_relaxed);
    archived_segment_count_.fetch_add(candidates.size(),
                                      std::memory_order_relaxed);
    archived_point_count_.fetch_add(source_point_count,
                                     std::memory_order_relaxed);
    cleanup_archived_segments();
  }

  void cleanup_archived_segments() {
    std::vector<std::shared_ptr<RawSegment>> doomed;
    {
      std::shared_lock<std::shared_mutex> state_lock(state_mutex_);
      for (const auto& [id, segment] : raw_segments_) {
        (void)id;
        if (segment->archived) doomed.push_back(segment);
      }
    }

    for (const auto& segment : doomed) {
      try {
        file_util::remove_if_exists(segment->path());
      } catch (const std::exception&) {
        continue;
      }
      std::unique_lock<std::shared_mutex> state_lock(state_mutex_);
      raw_segments_.erase(segment->id());
    }
  }

  std::int64_t select_rollup_tier(
      std::int64_t bucket_ns,
      const std::vector<std::shared_ptr<RollupFile>>& rollup_snapshot) const {
    std::int64_t selected = 0;
    for (std::int64_t tier : config_.tier_durations_ns) {
      if (tier <= bucket_ns && bucket_ns % tier == 0 && tier > selected) {
        selected = tier;
      }
    }
    if (selected != 0) return selected;

    for (const auto& file : rollup_snapshot) {
      const std::int64_t tier = file->granularity_ns;
      if (tier <= bucket_ns && bucket_ns % tier == 0 && tier > selected) {
        selected = tier;
      }
    }
    return selected;
  }
};

MetricStore::MetricStore(std::unique_ptr<Impl> impl)
    : impl_(std::move(impl)) {}

MetricStore::~MetricStore() { close(); }

std::unique_ptr<MetricStore> MetricStore::open(const StoreConfig& config) {
  auto impl = std::make_unique<MetricStore::Impl>();
  impl->initialize(config);
  return std::unique_ptr<MetricStore>(new MetricStore(std::move(impl)));
}

bool MetricStore::write(std::string_view metric, std::int64_t timestamp_ns,
                        double value) {
  return impl_ != nullptr && impl_->write(metric, timestamp_ns, value);
}

std::size_t MetricStore::write_batch(std::span<const Point> points) {
  std::size_t accepted = 0;
  for (const Point& point : points) {
    if (write(point.metric, point.timestamp_ns, point.value)) {
      ++accepted;
    }
  }
  return accepted;
}

std::vector<Aggregate> MetricStore::query(std::string_view metric,
                                         std::int64_t start_ns,
                                         std::int64_t end_ns,
                                         std::int64_t bucket_ns) const {
  if (impl_ == nullptr) return {};
  return impl_->query(metric, start_ns, end_ns, bucket_ns);
}

std::vector<Aggregate> MetricStore::query(std::string_view metric,
                                         std::int64_t start_ns,
                                         std::int64_t end_ns,
                                         TimeGranularity granularity) const {
  return query(metric, start_ns, end_ns,
               static_cast<std::int64_t>(granularity));
}

void MetricStore::archive_and_cleanup() {
  if (impl_ == nullptr) throw std::runtime_error("store is closed");
  impl_->archive_and_cleanup();
}

void MetricStore::wait_for_background_archive() {
  if (impl_ != nullptr) impl_->wait_for_background_archive();
}

void MetricStore::sync() {
  if (impl_ != nullptr) impl_->sync();
}

StoreStats MetricStore::stats() const {
  if (impl_ == nullptr) return {};
  return impl_->stats();
}

void MetricStore::close() {
  if (impl_ != nullptr) {
    impl_->close();
    impl_.reset();
  }
}

}  // namespace metric_downsample
