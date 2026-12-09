#pragma once

#include <filesystem>
#include <map>
#include <set>
#include <vector>

#include "lve/active_bitmap.hpp"
#include "lve/meta_journal.hpp"
#include "lve/types.hpp"

namespace lve {

struct ReconcileOptions {
  bool repair_bitmap = true;
  bool remove_obsolete_segments = true;
};

struct ReconciledState {
  RecoveryReport report;
  std::vector<ScannedRecord> records;
  std::vector<JournalEntry> journal;
  ActiveBitmap bitmap;
  std::map<Key, RecordId> latest_by_key;
  std::map<RecordId, ScannedRecord> records_by_id;
  std::set<SegmentId> obsolete_segments;
  std::set<SegmentId> journal_retired_segments;
};

class CrashReconciler {
public:
  static ReconciledState reconcile(const std::filesystem::path& directory,
                                   ReconcileOptions options = {});
};

}  // namespace lve
