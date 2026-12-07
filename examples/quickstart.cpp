// Minimal embeddable wiring example: a scripted ListerWatcher stands in for the
// real API client, a consumer loop applies deltas to the cache, and the
// periodic ResyncLoop feeds the DeltaFIFO. Build with the top-level CMake.

#include "gsb/cp/gsb_cp.hpp"

#include <chrono>
#include <iostream>
#include <thread>

using namespace gsb::cp;

namespace {

class DemoListerWatcher : public ListerWatcher {
public:
    ListSnapshot list() override {
        ListSnapshot snapshot;
        snapshot.resource_version = "1";
        snapshot.objects = {
            Object(ObjectKey{"apps", "web"}, "1", "replicas=3"),
            Object(ObjectKey{"apps", "db"}, "1", "replicas=1"),
        };
        return snapshot;
    }

    std::unique_ptr<WatchSource> watch(const std::string&) override {
        struct EmptyWatch : WatchSource {
            bool nextEvent(WatchEvent&) override { return false; }
            const WatchError& lastError() const override {
                static const WatchError clean;
                return clean;
            }
        };
        return std::make_unique<EmptyWatch>();
    }
};

} // namespace

int main() {
    DemoListerWatcher watcher;
    ObjectCache cache;
    DeltaFIFO fifo(defaultKeyFunc, &cache);
    Reflector reflector(watcher, fifo);

    reflector.bootstrap();
    std::cout << "List applied at resourceVersion " << reflector.lastResourceVersion()
              << ", synced " << reflector.lastReplaceReport().synced << " objects\n";

    ResyncLoop resync(fifo, std::chrono::milliseconds(100));

    int processed = 0;
    StopToken stop;
    std::thread consumer([&] {
        PopCallback handler = [&](const Deltas& batch) -> ProcessResult {
            for (const Delta& delta : batch) {
                cache.applyDelta(delta);
                std::cout << "  delta " << toString(delta.type) << ' '
                          << delta.object.key.str() << " rv=" << delta.object.rv
                          << (delta.isTombstone() ? " [DeletedFinalStateUnknown]" : "")
                          << '\n';
                ++processed;
            }
            return ProcessResult::success();
        };
        while (!stop.stopped()) {
            PopOutcome outcome = fifo.pop(handler, &stop);
            if (outcome.kind == PopOutcome::Kind::Closed ||
                outcome.kind == PopOutcome::Kind::Stopped) {
                break;
            }
            if (outcome.kind == PopOutcome::Kind::Retried) {
                std::cerr << "pop failed: " << outcome.error << "; retrying\n";
            }
        }
    });

    resync.start();
    std::this_thread::sleep_for(std::chrono::milliseconds(350));

    stop.stop();
    fifo.close();
    consumer.join();
    resync.stop();

    std::cout << "cache size=" << cache.size() << ", deltas processed=" << processed
              << ", resync ticks=" << resync.tickCount() << '\n';
    return 0;
}
