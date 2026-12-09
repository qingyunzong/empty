#pragma once

#include <filesystem>
#include <memory>
#include <span>
#include <unordered_map>
#include <vector>

#include "lve/active_bitmap.hpp"
#include "lve/bitmap_store.hpp"
#include "lve/crash_reconciler.hpp"
#include "lve/generation_barrier.hpp"
#include "lve/log_segment.hpp"
#include "lve/meta_journal.hpp"
#include "lve/ordered_key_tree.hpp"
#include "lve/types.hpp"

namespace lve {

struct ValueHandle {
  Key key = 0;
  std::uint64_t version = 1;
  ValueLocation location;
  std::shared_ptr<LogSegment> segment;
};

// A read lease keeps its generation barrier scope alive until the caller is
// finished with the raw handle and its segment payload.
class ValuePin {
public:
  ValuePin(GenerationBarrier::ReadScope scope, const ValueHandle* handle);
  ~ValuePin();

  ValuePin(const ValuePin&) = delete;
  ValuePin& operator=(const ValuePin&) = delete;
  ValuePin(ValuePin&&) noexcept;
  ValuePin& operator=(ValuePin&&) = delete;

  std::vector<std::byte> read() const;
  std::vector<std::byte> read_verified() const;
  const ValueHandle& handle() const { return *handle_; }

private:
  GenerationBarrier::ReadScope scope_;
  const ValueHandle* handle_;
  std::shared_ptr<LogSegment> segment_;
};

class LargeValueEngine {
public:
  static std::unique_ptr<LargeValueEngine> open(const std::filesystem::path& directory);

  ~LargeValueEngine();
  LargeValueEngine(const LargeValueEngine&) = delete;
  LargeValueEngine& operator=(const LargeValueEngine&) = delete;

  bool put(Key key, std::span<const std::byte> value, std::uint64_t version = 1);

  // The Reader must outlive the returned pin. The pin enters the barrier before
  // loading the ordered-tree pointer.
  std::unique_ptr<ValuePin> pin(Key key, GenerationBarrier::Reader& reader) const;
  std::vector<std::byte> get_verified(Key key);

  MigrationResult migrate_segment(SegmentId source_segment);
  MigrationResult migrate_all_active();

  void close();

  GenerationBarrier& barrier() noexcept { return barrier_; }
  const GenerationBarrier& barrier() const noexcept { return barrier_; }
  const ActiveBitmap& active_bitmap() const noexcept { return bitmap_; }
  const RecoveryReport& recovery_report() const noexcept { return report_; }

  std::vector<Key> keys() const { return tree_.keys(); }
  std::size_t key_count() const { return tree_.size(); }
  SegmentId active_segment_id() const {
    return active_segment_ ? active_segment_->id() : 0;
  }

private:
  explicit LargeValueEngine(std::filesystem::path directory);

  void load_recovered(const ReconciledState& state);
  std::shared_ptr<LogSegment> create_segment(SegmentId segment_id);
  void checkpoint_bitmap();
  MigrationResult migrate_batch(std::optional<SegmentId> source_segment);

  std::filesystem::path directory_;
  std::filesystem::path segments_directory_;
  std::filesystem::path metadata_directory_;

  std::unique_ptr<MetaJournal> journal_;
  BitmapStore bitmap_store_;
  ActiveBitmap bitmap_;
  OrderedKeyTree tree_;
  GenerationBarrier barrier_;
  std::mutex write_mutex_;

  std::unordered_map<const ValueHandle*, std::unique_ptr<ValueHandle>> owned_handles_;
  std::unordered_map<SegmentId, std::shared_ptr<LogSegment>> segments_;
  std::shared_ptr<LogSegment> active_segment_;

  SegmentId next_segment_id_ = 1;
  RecordId next_record_id_ = 1;
  MigrationId next_migration_id_ = 1;

  RecoveryReport report_;
  bool closed_ = false;
};

}  // namespace lve
