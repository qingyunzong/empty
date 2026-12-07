#pragma once

#include "gsb/cp/reflector.hpp"
#include "gsb/cp/store.hpp"

#include <chrono>
#include <condition_variable>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace gsb::cp::test_support {

// Cluster-scoped object: makeObj(name, resourceVersion[, payload]).
inline Object makeObj(const std::string& name, const std::string& resource_version,
                      std::string payload = {}) {
    if (payload.empty()) {
        payload = name + "@" + resource_version;
    }
    return Object(ObjectKey{"", name}, resource_version, std::move(payload));
}

// Namespaced object: makeNS(namespace, name, resourceVersion[, payload]).
inline Object makeNS(const std::string& namespace_name, const std::string& name,
                     const std::string& resource_version, std::string payload = {}) {
    if (payload.empty()) {
        payload = namespace_name + "/" + name + "@" + resource_version;
    }
    return Object(ObjectKey{namespace_name, name}, resource_version, std::move(payload));
}

// Scripted Watch stream: replays a fixed event list and terminates with a
// scripted WatchError (default: clean end with code 0).
class ScriptedWatchSource : public WatchSource {
public:
    std::vector<WatchEvent> events;
    WatchError terminal;
    std::size_t cursor = 0;

    bool nextEvent(WatchEvent& out) override {
        if (cursor < events.size()) {
            out = events[cursor++];
            return true;
        }
        return false;
    }

    const WatchError& lastError() const override { return terminal; }
};

// Scripted ListerWatcher: List() and Watch() consume queued scripts in order.
class ScriptedListerWatcher : public ListerWatcher {
public:
    std::deque<ListSnapshot> lists;
    std::deque<std::unique_ptr<ScriptedWatchSource>> watches;
    int list_calls = 0;
    int watch_calls = 0;

    ListSnapshot list() override {
        ++list_calls;
        if (!lists.empty()) {
            ListSnapshot snapshot = std::move(lists.front());
            lists.pop_front();
            return snapshot;
        }
        return ListSnapshot{};
    }

    std::unique_ptr<WatchSource> watch(const std::string& resource_version) override {
        (void)resource_version;
        ++watch_calls;
        if (!watches.empty()) {
            std::unique_ptr<ScriptedWatchSource> source = std::move(watches.front());
            watches.pop_front();
            return source;
        }
        return std::make_unique<ScriptedWatchSource>();
    }
};

// Reusable gate for deterministic multi-threaded interleaving tests.
class Gate {
public:
    void open() {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            open_ = true;
        }
        condition_.notify_all();
    }

    bool waitUntilOpen(std::chrono::milliseconds timeout = std::chrono::milliseconds(5000)) {
        std::unique_lock<std::mutex> lock(mutex_);
        return condition_.wait_for(lock, timeout, [this] { return open_; });
    }

private:
    std::mutex mutex_;
    std::condition_variable condition_;
    bool open_ = false;
};

// Records finalizer-cleanup invocations driven by tombstone deltas.
class FinalizerSink {
public:
    std::vector<ObjectKey> cleaned;

    void cleanup(const Delta& tombstone) { cleaned.push_back(tombstone.object.key); }
};

// Drains every currently queued key with a callback that applies deltas to the
// cache and records them. Returns the flattened delta stream in pop order.
inline std::vector<Delta> drainIntoCache(DeltaFIFO& fifo, ObjectCache& cache) {
    std::vector<Delta> recorded;
    PopCallback callback = [&](const Deltas& batch) -> ProcessResult {
        for (const Delta& delta : batch) {
            cache.applyDelta(delta);
            recorded.push_back(delta);
        }
        return ProcessResult::success();
    };
    while (true) {
        PopOutcome outcome = fifo.popOnce(callback);
        if (outcome.kind == PopOutcome::Kind::Empty ||
            outcome.kind == PopOutcome::Kind::Closed) {
            break;
        }
    }
    return recorded;
}

} // namespace gsb::cp::test_support
