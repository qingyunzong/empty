#include "ps/persistent_store.hpp"

#include <sys/file.h>

#include <algorithm>
#include <utility>

namespace ps {

PersistentSkipList::PersistentSkipList(
    Config config,
    std::unique_ptr<LockFreeSkipList> skip_list,
    std::unique_ptr<WalLog> wal,
    std::unique_ptr<SnapshotStore> snapshots,
    RecoveryReport recovery)
    : config_(std::move(config)),
      map_(std::move(skip_list)),
      wal_(std::move(wal)),
      snapshots_(std::move(snapshots)),
      recovery_(std::move(recovery)) {}

std::unique_ptr<PersistentSkipList> PersistentSkipList::open(Config config) {
    ensure_directory(config.directory);

    const std::filesystem::path lock_path = config.directory / "ps.lock";
    File lock_file = File::open_write_create(lock_path);
    if (::flock(lock_file.fd(), LOCK_EX | LOCK_NB) != 0) {
        throw PsError("another PersistentSkipList process owns " + config.directory.string());
    }

    const auto recovery_started = std::chrono::steady_clock::now();

    auto snapshots = std::make_unique<SnapshotStore>(config.directory / "snapshots", config);
    auto wal = std::make_unique<WalLog>(config.directory / "wal", config);

    RecoveryReport report;
    report.temporary_artifacts_removed =
        snapshots->cleanup_temporary_files() + wal->cleanup_temporary_files();

    SnapshotLoadResult snapshot_load = snapshots->load_best_and_repair();
    report.invalid_snapshots_removed = snapshot_load.invalid_removed;

    auto skip_list = std::make_unique<LockFreeSkipList>();
    WalScanSummary wal_scan;

    const auto apply_wal_record = [&](const WalRecord& record) {
        if (record.sequence <= report.snapshot_anchor) {
            return;
        }
        if (record.operation == WalOperation::Put) {
            skip_list->put(record.key, record.sequence, record.value);
        } else {
            skip_list->erase(record.key, record.sequence);
        }
        ++report.wal_records_replayed;
    };

    if (snapshot_load.best.has_value()) {
        const LoadedSnapshot& snapshot = *snapshot_load.best;
        const SnapshotData& anchor = snapshot.data;

        report.used_snapshot = true;
        report.snapshot_anchor = anchor.anchor_sequence;
        report.snapshot_entries = anchor.entries.size();
        std::error_code size_error;
        report.snapshot_bytes = std::filesystem::file_size(snapshot.path, size_error);

        for (const Entry& entry : anchor.entries) {
            skip_list->put(entry.key, entry.version_seq, entry.value);
        }

        wal_scan = wal->replay_from_anchor(
            anchor.anchor_wal_segment,
            anchor.anchor_wal_offset,
            anchor.anchor_sequence,
            apply_wal_record);

        // Publish the selected self-validated snapshot as the authoritative manifest.
        snapshots->publish_manifest(anchor, snapshot.filename);

        if (config.garbage_collect_wal_segments) {
            report.wal_segments_removed = wal->remove_segments_up_to(anchor.anchor_wal_segment);
        }
    } else {
        wal_scan = wal->replay_all(apply_wal_record);
    }

    report.wal_bytes_scanned = wal_scan.bytes_scanned;
    report.incomplete_bytes_removed = wal_scan.incomplete_bytes;
    wal->adopt_sequence(std::max(report.snapshot_anchor, wal_scan.last_sequence));

    report.elapsed = std::chrono::steady_clock::now() - recovery_started;

    auto store = std::unique_ptr<PersistentSkipList>(
        new PersistentSkipList(config, std::move(skip_list), std::move(wal),
                               std::move(snapshots), report));
    store->lock_file_ = std::move(lock_file);
    return store;
}

PersistentSkipList::~PersistentSkipList() {
    close();
}

Seq PersistentSkipList::put(Key key, std::string_view value) {
    if (closed_) {
        throw PsError("PersistentSkipList is closed");
    }

    std::shared_lock<std::shared_mutex> commit_lock(commit_gate_);
    const Seq sequence = wal_->append(WalOperation::Put, key, value);
    map_->put(key, sequence, value);
    committed_operations_.fetch_add(1, std::memory_order_relaxed);
    return sequence;
}

Seq PersistentSkipList::erase(Key key) {
    if (closed_) {
        throw PsError("PersistentSkipList is closed");
    }

    std::shared_lock<std::shared_mutex> commit_lock(commit_gate_);
    const Seq sequence = wal_->append(WalOperation::Delete, key, std::string_view{});
    map_->erase(key, sequence);
    committed_operations_.fetch_add(1, std::memory_order_relaxed);
    return sequence;
}

std::optional<std::string> PersistentSkipList::get(Key key) const {
    if (closed_) {
        throw PsError("PersistentSkipList is closed");
    }
    return map_->get(key);
}

std::vector<Entry> PersistentSkipList::entries() const {
    if (closed_) {
        throw PsError("PersistentSkipList is closed");
    }
    return map_->snapshot_entries();
}

CheckpointReport PersistentSkipList::checkpoint() {
    std::lock_guard<std::mutex> checkpoint_lock(checkpoint_mutex_);
    if (closed_) {
        throw PsError("PersistentSkipList is closed");
    }

    const auto started = std::chrono::steady_clock::now();
    SnapshotData snapshot;
    WrittenSnapshot written;

    {
        std::unique_lock<std::shared_mutex> barrier(commit_gate_);
        snapshot.anchor_sequence = wal_->last_sequence();
        snapshot.anchor_wal_segment = wal_->current_segment_id();
        snapshot.anchor_wal_offset = wal_->current_segment_size();
        snapshot.entries = map_->snapshot_entries();

        // The anchored segment now ends exactly at the anchor record. Rotate so
        // all later concurrent writes land in a newer segment.
        wal_->rotate();
    }

    written = snapshots_->write_snapshot(snapshot);
    snapshots_->publish_manifest(snapshot, written.filename);
    snapshots_->remove_old_snapshots(written.filename);

    CheckpointReport report;
    report.anchor_sequence = snapshot.anchor_sequence;
    report.live_entries = snapshot.entries.size();
    report.snapshot_bytes = written.bytes;
    report.anchor_wal_segment = snapshot.anchor_wal_segment;
    report.anchor_wal_offset = snapshot.anchor_wal_offset;
    if (config_.garbage_collect_wal_segments) {
        report.wal_segments_removed =
            wal_->remove_segments_up_to(snapshot.anchor_wal_segment);
    }
    report.elapsed = std::chrono::steady_clock::now() - started;
    last_checkpoint_ = report;
    return report;
}

std::future<CheckpointReport> PersistentSkipList::checkpoint_async() {
    return std::async(std::launch::async, [this]() { return checkpoint(); });
}

void PersistentSkipList::close() {
    if (closed_) {
        return;
    }
    closed_ = true;
    if (wal_) {
        wal_->close();
    }
    lock_file_.close();
}

StoreStats PersistentSkipList::stats() const {
    StoreStats stats;
    stats.next_sequence = wal_ ? wal_->last_sequence() + 1 : 1;
    stats.live_keys = map_ ? map_->live_count() : 0;
    stats.committed_operations = committed_operations_.load(std::memory_order_relaxed);
    stats.recovery = recovery_;
    stats.last_checkpoint = last_checkpoint_;
    return stats;
}

} // namespace ps
