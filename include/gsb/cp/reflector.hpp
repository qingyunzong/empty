#pragma once

#include "gsb/cp/delta_fifo.hpp"
#include "gsb/cp/version.hpp"

#include <chrono>
#include <cstdint>
#include <memory>
#include <string>

namespace gsb::cp {

// Full List snapshot: authoritative object set plus the revision checkpoint
// from which the incremental Watch stream must start.
struct ListSnapshot {
    std::vector<Object> objects;
    std::string resource_version;
};

// One incremental Watch stream. nextEvent() pumps the next event; when it
// returns false the stream has ended and lastError() describes why. A 410
// WatchError signals a compaction gap that requires a List + Replace rebuild.
class WatchSource {
public:
    virtual ~WatchSource() = default;
    virtual bool nextEvent(WatchEvent& out) = 0;
    virtual const WatchError& lastError() const = 0;
};

// Source of List snapshots and Watch streams. In production this is backed by
// the orchestrator's API client; tests supply deterministic scripted fakes.
class ListerWatcher {
public:
    virtual ~ListerWatcher() = default;
    virtual ListSnapshot list() = 0;
    virtual std::unique_ptr<WatchSource> watch(const std::string& resource_version) = 0;
};

struct ReflectorOptions {
    // Maximum number of list-watch epochs for run(); 0 means run until stop.
    // The deterministic test suite uses a small bound for end-to-end runs.
    std::uint64_t max_epochs = 0;
    // Delay before restarting an epoch after a non-410 stream failure.
    std::chrono::milliseconds retry_delay{0};
};

struct IngestResult {
    enum class Status {
        Accepted,       // event passed the version guard and reached the FIFO
        Bookmark,       // bookmark only advanced the revision checkpoint
        StaleRejected,  // older resourceVersion rolled backwards; dropped
    };

    Status status = Status::Accepted;
    std::string resource_version;
};

struct ReflectorStats {
    std::uint64_t lists = 0;
    std::uint64_t watch_events_accepted = 0;
    std::uint64_t bookmarks = 0;
    std::uint64_t stale_rejected = 0;
    std::uint64_t gone_reconnects = 0;
    std::uint64_t tombstones_synthesized = 0;
};

// Drives the List -> Watch -> guard -> DeltaFIFO pipeline.
//
// Version ordering: the Reflector keeps a monotonic high-water resourceVersion
// initialized from each List snapshot. Watch events carrying an older
// revision are counted as stale and never reach the queue, preventing state
// regression from reordered/redelivered events.
//
// 410 Gone: when a Watch stream terminates with status 410 (revision compacted
// server-side), the Reflector performs a fresh List and an atomic
// DeltaFIFO::Replace. Replace reconciles the new snapshot against the local
// cache and enqueues DeletedFinalStateUnknown tombstones for keys that
// disappeared during the disconnect, so finalizer cleanup cannot miss them.
//
// The Reflector itself is driven by one pump thread; its counters are not
// internally synchronized. The DeltaFIFO and cache are thread-safe.
class Reflector {
public:
    Reflector(ListerWatcher& lister_watcher,
              DeltaFIFO& fifo,
              ReflectorOptions options = {});

    const std::string& lastResourceVersion() const noexcept;
    const ReflectorStats& stats() const noexcept;
    const ReplaceReport& lastReplaceReport() const noexcept;
    const ReflectorOptions& options() const noexcept;

    // Consume a full List snapshot: atomic Replace into the FIFO (Sync deltas +
    // missing-key tombstones) and reset the version checkpoint.
    ListSnapshot bootstrap();

    // Version-guard and route one Watch event into the FIFO.
    IngestResult ingest(const WatchEvent& event);

    // Handle a 410/compaction gap by re-listing and atomically replacing.
    ListSnapshot rebuildAfterGone(const WatchError& error);

    // Run list-watch epochs until StopToken is set or max_epochs is reached.
    // 410 ends the current epoch immediately and the next epoch re-lists.
    void run(StopToken& stop);

private:
    void pumpWatch(WatchSource& source, StopToken& stop);
    void sleepRetryDelay() const;

    ListerWatcher& lister_watcher_;
    DeltaFIFO& fifo_;
    ReflectorOptions options_;
    VersionGuard guard_;
    ReflectorStats stats_;
    ReplaceReport last_report_;
};

} // namespace gsb::cp
