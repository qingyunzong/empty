#include "gsb/cp/reflector.hpp"

#include <exception>
#include <thread>
#include <utility>

namespace gsb::cp {

Reflector::Reflector(ListerWatcher& lister_watcher, DeltaFIFO& fifo,
                     ReflectorOptions options)
    : lister_watcher_(lister_watcher),
      fifo_(fifo),
      options_(std::move(options)) {}

const std::string& Reflector::lastResourceVersion() const noexcept {
    return guard_.highWater();
}

const ReflectorStats& Reflector::stats() const noexcept {
    return stats_;
}

const ReplaceReport& Reflector::lastReplaceReport() const noexcept {
    return last_report_;
}

const ReflectorOptions& Reflector::options() const noexcept {
    return options_;
}

ListSnapshot Reflector::bootstrap() {
    ListSnapshot snapshot = lister_watcher_.list();

    last_report_ = fifo_.replace(snapshot.objects, snapshot.resource_version);
    stats_.lists += 1;
    stats_.tombstones_synthesized += last_report_.tombstones;

    // The List revision is the authoritative checkpoint for the next Watch.
    guard_.reset(snapshot.resource_version);
    return snapshot;
}

IngestResult Reflector::ingest(const WatchEvent& event) {
    const std::string revision = event.eventResourceVersion();

    if (event.type == EventType::Bookmark) {
        if (!guard_.accept(revision)) {
            stats_.stale_rejected += 1;
            return IngestResult{IngestResult::Status::StaleRejected, revision};
        }
        stats_.bookmarks += 1;
        return IngestResult{IngestResult::Status::Bookmark, guard_.highWater()};
    }

    if (!guard_.accept(revision)) {
        // Rolled-back / compacted-redelivery revision: drop before touching the
        // queue so an older state can never overwrite newer queued work.
        stats_.stale_rejected += 1;
        return IngestResult{IngestResult::Status::StaleRejected, revision};
    }

    stats_.watch_events_accepted += 1;
    switch (event.type) {
    case EventType::Added:
        fifo_.add(event.object);
        break;
    case EventType::Modified:
        fifo_.update(event.object);
        break;
    case EventType::Deleted:
        fifo_.remove(event.object);
        break;
    case EventType::Bookmark:
        break; // handled above
    }

    return IngestResult{IngestResult::Status::Accepted, guard_.highWater()};
}

ListSnapshot Reflector::rebuildAfterGone(const WatchError& error) {
    (void)error; // The 410 condition is the caller's contract; rebuild is identical.
    stats_.gone_reconnects += 1;
    return bootstrap();
}

void Reflector::pumpWatch(WatchSource& source, StopToken& stop) {
    WatchEvent event;
    while (!stop.stopped()) {
        if (!source.nextEvent(event)) {
            break;
        }
        ingest(event);
    }
}

void Reflector::sleepRetryDelay() const {
    if (options_.retry_delay.count() > 0) {
        std::this_thread::sleep_for(options_.retry_delay);
    }
}

void Reflector::run(StopToken& stop) {
    std::uint64_t epochs = 0;

    while (!stop.stopped()) {
        if (options_.max_epochs != 0 && epochs >= options_.max_epochs) {
            break;
        }
        epochs += 1;

        ListSnapshot snapshot;
        try {
            snapshot = bootstrap();
        } catch (const std::exception&) {
            // A failing List ends this epoch; retry after the configured delay.
            if (stop.stopped()) {
                break;
            }
            sleepRetryDelay();
            continue;
        }

        std::unique_ptr<WatchSource> source;
        try {
            source = lister_watcher_.watch(snapshot.resource_version);
        } catch (const std::exception&) {
            sleepRetryDelay();
            continue;
        }
        if (!source) {
            sleepRetryDelay();
            continue;
        }

        pumpWatch(*source, stop);

        const WatchError& error = source->lastError();
        if (error.gone()) {
            // Compaction gap: next epoch performs the atomic List + Replace
            // rebuild and synthesizes tombstones for vanished objects.
            stats_.gone_reconnects += 1;
            continue;
        }
        if (stop.stopped()) {
            break;
        }
        // Clean stream end or a non-410 error: restart the list-watch epoch.
        sleepRetryDelay();
    }
}

} // namespace gsb::cp
