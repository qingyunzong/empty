#pragma once

#include "ps/file_io.hpp"
#include "ps/skip_list.hpp"
#include "ps/snapshot.hpp"
#include "ps/types.hpp"
#include "ps/wal.hpp"

#include <atomic>
#include <chrono>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <vector>

namespace ps {

// Embeddable persistent ordered key-value kernel.
//
// Durability order is: assign monotonic sequence -> append CRC WAL frame ->
// apply to the lock-free skip list. A checkpoint takes a barrier-consistent
// state, anchors it to a WAL segment/offset/sequence, atomically publishes a
// checksummed snapshot and manifest, then garbage-collects covered WAL segments.
class PersistentSkipList {
public:
    static std::unique_ptr<PersistentSkipList> open(Config config);

    ~PersistentSkipList();

    PersistentSkipList(const PersistentSkipList&) = delete;
    PersistentSkipList& operator=(const PersistentSkipList&) = delete;

    // Returns the monotonic WAL sequence assigned to the mutation.
    Seq put(Key key, std::string_view value);
    Seq erase(Key key);
    [[nodiscard]] std::optional<std::string> get(Key key) const;
    [[nodiscard]] std::vector<Entry> entries() const;

    CheckpointReport checkpoint();
    std::future<CheckpointReport> checkpoint_async();

    void close();

    [[nodiscard]] const RecoveryReport& recovery_report() const noexcept { return recovery_; }
    [[nodiscard]] StoreStats stats() const;

private:
    PersistentSkipList(Config config,
                       std::unique_ptr<LockFreeSkipList> skip_list,
                       std::unique_ptr<WalLog> wal,
                       std::unique_ptr<SnapshotStore> snapshots,
                       RecoveryReport recovery);

    Config config_;
    std::unique_ptr<LockFreeSkipList> map_;
    std::unique_ptr<WalLog> wal_;
    std::unique_ptr<SnapshotStore> snapshots_;
    File lock_file_;

    std::shared_mutex commit_gate_;
    std::mutex checkpoint_mutex_;
    std::atomic<std::uint64_t> committed_operations_{0};

    RecoveryReport recovery_;
    CheckpointReport last_checkpoint_;
    bool closed_ = false;
};

} // namespace ps
