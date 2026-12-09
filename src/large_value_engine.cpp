#include "lve/large_value_engine.hpp"

#include <algorithm>
#include <array>
#include <optional>
#include <set>
#include <utility>

#include "lve/codec.hpp"
#include "lve/crc32.hpp"
#include "lve/crash_hooks.hpp"
#include "lve/file_util.hpp"

namespace lve {

ValuePin::ValuePin(GenerationBarrier::ReadScope scope, const ValueHandle* handle)
    : scope_(std::move(scope)), handle_(handle), segment_(handle->segment) {}

ValuePin::~ValuePin() = default;

ValuePin::ValuePin(ValuePin&&) noexcept = default;

std::vector<std::byte> ValuePin::read() const {
  return segment_->read_range(handle_->location.offset, handle_->location.length);
}

std::vector<std::byte> ValuePin::read_verified() const {
  std::vector<std::byte> payload = read();
  if (crc32_ieee(payload) != handle_->location.crc32) {
    throw LveError("large value CRC mismatch for key " + std::to_string(handle_->key));
  }
  return payload;
}

LargeValueEngine::LargeValueEngine(std::filesystem::path directory)
    : directory_(std::move(directory)),
      segments_directory_(directory_ / "segments"),
      metadata_directory_(directory_ / "meta"),
      bitmap_store_(metadata_directory_) {
  file_util::ensure_directory(segments_directory_);
  file_util::ensure_directory(metadata_directory_);
}

LargeValueEngine::~LargeValueEngine() {
  try {
    close();
  } catch (...) {
    // Destructors must not throw. Callers may call close() explicitly to observe errors.
  }
}

std::unique_ptr<LargeValueEngine> LargeValueEngine::open(const std::filesystem::path& directory) {
  ReconcileOptions options;
  ReconciledState state = CrashReconciler::reconcile(directory, options);
  auto engine = std::unique_ptr<LargeValueEngine>(new LargeValueEngine(directory));
  engine->load_recovered(state);
  return engine;
}

void LargeValueEngine::load_recovered(const ReconciledState& state) {
  report_ = state.report;
  bitmap_ = state.bitmap;

  journal_ = std::make_unique<MetaJournal>(metadata_directory_ / "journal.log");
  journal_->open();

  for (const auto& entry : std::filesystem::directory_iterator(segments_directory_)) {
    if (!entry.is_regular_file()) {
      continue;
    }
    const std::string name = entry.path().filename().string();
    constexpr std::string_view prefix = "segment-";
    constexpr std::string_view suffix = ".log";
    if (!name.starts_with(prefix) || !name.ends_with(suffix)) {
      continue;
    }
    const std::string digits =
        name.substr(prefix.size(), name.size() - prefix.size() - suffix.size());
    if (digits.empty() || digits.find_first_not_of("0123456789") != std::string::npos) {
      continue;
    }
    const SegmentId segment_id = static_cast<SegmentId>(std::stoull(digits));
    auto segment = LogSegment::open(entry.path(), segment_id);
    segments_.emplace(segment_id, segment);
    next_segment_id_ = std::max(next_segment_id_, segment_id + 1);
  }

  for (const auto& [key, record_id] : state.latest_by_key) {
    const auto record_it = state.records_by_id.find(record_id);
    if (record_it == state.records_by_id.end()) {
      throw LveError("recovered active record " + std::to_string(record_id) +
                     " for key " + std::to_string(key) + " is unavailable");
    }
    const ScannedRecord& record = record_it->second;
    const auto segment_it = segments_.find(record.segment_id);
    if (segment_it == segments_.end()) {
      throw LveError("recovered segment " + std::to_string(record.segment_id) +
                     " is not open for key " + std::to_string(key));
    }

    auto handle = std::make_unique<ValueHandle>();
    handle->key = key;
    handle->version = record.version;
    handle->location = ValueLocation{
        record.segment_id,
        record.offset,
        record.length,
        record.crc32,
        record.record_id,
        record.version,
    };
    handle->segment = segment_it->second;

    ValueHandle* raw = handle.get();
    owned_handles_.emplace(raw, std::move(handle));
    if (!tree_.install(key, raw)) {
      throw LveError("duplicate recovered key " + std::to_string(key));
    }
    next_record_id_ = std::max(next_record_id_, record_id + 1);
  }

  for (const JournalEntry& entry : state.journal) {
    next_migration_id_ = std::max(next_migration_id_, entry.migration_id + 1);
  }

  if (segments_.empty()) {
    active_segment_ = create_segment(next_segment_id_++);
  } else {
    const auto active_it = std::max_element(
        segments_.begin(), segments_.end(),
        [](const auto& left, const auto& right) { return left.first < right.first; });
    active_segment_ = active_it->second;
  }
}

std::shared_ptr<LogSegment> LargeValueEngine::create_segment(SegmentId segment_id) {
  const std::filesystem::path path = segment_file_path(segments_directory_, segment_id);
  auto segment = LogSegment::create(path, segment_id);
  segments_.emplace(segment_id, segment);
  return segment;
}

void LargeValueEngine::checkpoint_bitmap() {
  bitmap_store_.save(bitmap_);
}

bool LargeValueEngine::put(Key key, std::span<const std::byte> value, std::uint64_t version) {
  std::lock_guard<std::mutex> write_lock(write_mutex_);
  if (closed_) {
    throw LveError("engine is closed");
  }
  if (!active_segment_) {
    active_segment_ = create_segment(next_segment_id_++);
  }

  ValueHandle* old_handle = tree_.load(key);
  const RecordId new_record_id = next_record_id_++;
  const RecordWrite record_write{new_record_id, key, version};
  const ValueLocation location = active_segment_->append_record(record_write, value);

  JournalEntry record_entry{};
  record_entry.type = JournalType::kRecordAppended;
  record_entry.segment_id = location.segment_id;
  record_entry.record_id = new_record_id;
  record_entry.key = key;
  record_entry.value = value.size();
  record_entry.checksum = location.crc32;
  journal_->append(record_entry);

  auto new_handle = std::make_unique<ValueHandle>();
  new_handle->key = key;
  new_handle->version = version;
  new_handle->location = location;
  new_handle->segment = active_segment_;
  ValueHandle* new_raw = new_handle.get();
  owned_handles_.emplace(new_raw, std::move(new_handle));

  JournalEntry commit_entry{};
  commit_entry.type = JournalType::kKeyCommitted;
  commit_entry.key = key;
  commit_entry.old_record_id = old_handle ? old_handle->location.record_id : 0;
  commit_entry.new_record_id = new_record_id;
  commit_entry.value = version;
  journal_->append(commit_entry);

  if (old_handle == nullptr) {
    if (!tree_.install(key, new_raw)) {
      throw LveError("key appeared concurrently during insert: " + std::to_string(key));
    }
  } else {
    ValueHandle* expected = old_handle;
    if (!tree_.compare_and_swap(key, expected, new_raw)) {
      throw LveError("conditional pointer CAS failed for key " + std::to_string(key));
    }
  }

  bitmap_.set(new_record_id, true);
  if (old_handle != nullptr) {
    bitmap_.set(old_handle->location.record_id, false);
  }
  checkpoint_bitmap();
  return true;
}

std::unique_ptr<ValuePin> LargeValueEngine::pin(Key key,
                                                GenerationBarrier::Reader& reader) const {
  GenerationBarrier::ReadScope scope = reader.enter();
  ValueHandle* handle = tree_.load(key);
  if (handle == nullptr) {
    return nullptr;
  }
  return std::make_unique<ValuePin>(std::move(scope), handle);
}

std::vector<std::byte> LargeValueEngine::get_verified(Key key) {
  GenerationBarrier::Reader reader(barrier_);
  std::unique_ptr<ValuePin> pin = this->pin(key, reader);
  if (pin == nullptr) {
    throw LveError("key not found: " + std::to_string(key));
  }
  return pin->read_verified();
}

MigrationResult LargeValueEngine::migrate_segment(SegmentId source_segment) {
  return migrate_batch(std::optional<SegmentId>(source_segment));
}

MigrationResult LargeValueEngine::migrate_all_active() {
  return migrate_batch(std::nullopt);
}

MigrationResult LargeValueEngine::migrate_batch(std::optional<SegmentId> source_segment) {
  std::lock_guard<std::mutex> write_lock(write_mutex_);
  if (closed_) {
    throw LveError("engine is closed");
  }
  if (!active_segment_) {
    active_segment_ = create_segment(next_segment_id_++);
  }

  const SegmentId destination_segment_id = next_segment_id_++;
  std::shared_ptr<LogSegment> destination = create_segment(destination_segment_id);
  active_segment_ = destination;

  const MigrationId migration_id = next_migration_id_++;
  JournalEntry begin_entry{};
  begin_entry.type = JournalType::kMigrationBegin;
  begin_entry.migration_id = migration_id;
  begin_entry.segment_id = source_segment.value_or(0);
  begin_entry.value = tree_.size();
  journal_->append(begin_entry);
  LVE_CRASH_POINT("migration:after_begin");

  std::vector<std::pair<Key, ValueHandle*>> planned;
  tree_.for_each([&](Key key, ValueHandle* handle) {
    if (!source_segment.has_value() || handle->location.segment_id == *source_segment) {
      planned.emplace_back(key, handle);
    }
  });

  MigrationResult result;
  result.migration_id = migration_id;
  result.source_segment = source_segment.value_or(0);
  result.destination_segment = destination_segment_id;

  std::vector<ValueHandle*> retired_handles;
  for (const auto& [key, old_handle] : planned) {
    LVE_CRASH_POINT("migration:entry_start");
    std::vector<std::byte> payload =
        old_handle->segment->read_range(old_handle->location.offset,
                                         old_handle->location.length);
    if (crc32_ieee(payload) != old_handle->location.crc32) {
      throw LveError("old payload CRC mismatch while migrating key " + std::to_string(key));
    }

    const RecordId new_record_id = next_record_id_++;
    const RecordWrite record_write{new_record_id, key, old_handle->version};
    const ValueLocation new_location = destination->append_record(record_write, payload);

    JournalEntry record_entry{};
    record_entry.type = JournalType::kRecordAppended;
    record_entry.segment_id = destination_segment_id;
    record_entry.record_id = new_record_id;
    record_entry.key = key;
    record_entry.value = payload.size();
    record_entry.checksum = new_location.crc32;
    journal_->append(record_entry);

    auto new_handle = std::make_unique<ValueHandle>();
    new_handle->key = key;
    new_handle->version = old_handle->version;
    new_handle->location = new_location;
    new_handle->segment = destination;
    ValueHandle* new_raw = new_handle.get();
    owned_handles_.emplace(new_raw, std::move(new_handle));

    JournalEntry migration_entry{};
    migration_entry.type = JournalType::kMigrationEntry;
    migration_entry.migration_id = migration_id;
    migration_entry.segment_id = destination_segment_id;
    migration_entry.record_id = new_record_id;
    migration_entry.key = key;
    migration_entry.old_record_id = old_handle->location.record_id;
    migration_entry.new_record_id = new_record_id;
    migration_entry.value = payload.size();
    migration_entry.checksum = new_location.crc32;
    journal_->append(migration_entry);

    ValueHandle* expected = old_handle;
    if (!tree_.compare_and_swap(key, expected, new_raw)) {
      throw LveError("migration CAS failed for key " + std::to_string(key));
    }
    LVE_CRASH_POINT("migration:after_cas");

    bitmap_.set(new_record_id, true);
    bitmap_.set(old_handle->location.record_id, false);
    retired_handles.push_back(old_handle);
    ++result.moved_keys;
    result.moved_bytes += payload.size();
  }

  JournalEntry complete_entry{};
  complete_entry.type = JournalType::kMigrationComplete;
  complete_entry.migration_id = migration_id;
  journal_->append(complete_entry);
  LVE_CRASH_POINT("migration:after_complete");

  checkpoint_bitmap();

  LVE_CRASH_POINT("migration:before_grace");
  barrier_.wait_grace();
  LVE_CRASH_POINT("migration:after_grace");

  std::set<SegmentId> source_segments;
  if (source_segment.has_value()) {
    source_segments.insert(*source_segment);
  } else {
    for (ValueHandle* old_handle : retired_handles) {
      source_segments.insert(old_handle->location.segment_id);
    }
  }

  for (const SegmentId source_id : source_segments) {
    JournalEntry retired_entry{};
    retired_entry.type = JournalType::kSegmentRetired;
    retired_entry.migration_id = migration_id;
    retired_entry.segment_id = source_id;
    journal_->append(retired_entry);

    LVE_CRASH_POINT("migration:before_unlink");
    const auto segment_it = segments_.find(source_id);
    if (segment_it != segments_.end()) {
      segment_it->second->unlink_file();
    }
    LVE_CRASH_POINT("migration:after_unlink");
    segments_.erase(source_id);
    result.reclaimed_segments.push_back(source_id);
  }
  file_util::fsync_directory(segments_directory_);
  LVE_CRASH_POINT("migration:after_directory_fsync");

  for (ValueHandle* old_handle : retired_handles) {
    const auto handle_it = owned_handles_.find(old_handle);
    if (handle_it != owned_handles_.end()) {
      owned_handles_.erase(handle_it);
    }
  }

  return result;
}

void LargeValueEngine::close() {
  if (closed_) {
    return;
  }
  closed_ = true;
  checkpoint_bitmap();
  if (journal_) {
    journal_->sync();
  }
}

}  // namespace lve
