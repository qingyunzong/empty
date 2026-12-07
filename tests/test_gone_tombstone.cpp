#include "fakes.hpp"
#include "test_harness.hpp"

#include "gsb/cp/delta_fifo.hpp"
#include "gsb/cp/reflector.hpp"
#include "gsb/cp/store.hpp"

using namespace gsb::cp;
using namespace gsb::cp::test_support;

TEST_CASE(gone_410_replace_synthesizes_deleted_final_state_unknown) {
    ScriptedListerWatcher lister_watcher;
    ObjectCache cache;
    DeltaFIFO fifo(defaultKeyFunc, &cache);
    Reflector reflector(lister_watcher, fifo);

    // Initial full List snapshot: A, B, C all at revision 1.
    ListSnapshot initial;
    initial.resource_version = "1";
    initial.objects = {
        makeNS("ns", "a", "1", "spec-a-v1"),
        makeNS("ns", "b", "1", "spec-b-v1"),
        makeNS("ns", "c", "1", "spec-c-v1"),
    };
    lister_watcher.lists.push_back(initial);

    reflector.bootstrap();
    CHECK_EQ(reflector.stats().lists, 1u);

    // The controller consumer drains the initial Sync batch into its cache.
    std::vector<Delta> initial_stream = drainIntoCache(fifo, cache);
    CHECK_EQ(initial_stream.size(), 3u);
    CHECK_EQ(cache.size(), 3u);
    CHECK(cache.get(ObjectKey{"ns", "c"}).has_value());

    // Live watch delivers an update for A at revision 2.
    WatchEvent modified_a;
    modified_a.type = EventType::Modified;
    modified_a.object = makeNS("ns", "a", "2", "spec-a-v2");
    modified_a.rv = "2";
    CHECK(reflector.ingest(modified_a).status == IngestResult::Status::Accepted);

    std::vector<Delta> update_stream = drainIntoCache(fifo, cache);
    CHECK_EQ(update_stream.size(), 1u);
    CHECK_EQ(cache.get(ObjectKey{"ns", "a"})->rv, std::string("2"));
    CHECK_EQ(reflector.stats().stale_rejected, 0u);

    // Network flash + server-side compaction: the watch dies with 410 Gone.
    WatchError gone;
    gone.code = 410;
    gone.message = "resourceVersion \"1\" is too old (etcd compaction)";
    CHECK(gone.gone());

    // Atomic Replace resync: fresh List at revision 20 returns A and B only.
    // C was deleted while the stream was broken; its deletion event was lost.
    ListSnapshot relist;
    relist.resource_version = "20";
    relist.objects = {
        makeNS("ns", "a", "2", "spec-a-v2"),
        makeNS("ns", "b", "1", "spec-b-v1"),
    };
    lister_watcher.lists.push_back(relist);

    ListSnapshot rebuilt = reflector.rebuildAfterGone(gone);
    CHECK_EQ(rebuilt.resource_version, std::string("20"));
    CHECK_EQ(reflector.lastResourceVersion(), std::string("20"));
    CHECK_EQ(reflector.stats().gone_reconnects, 1u);
    CHECK_EQ(reflector.stats().lists, 2u);

    const ReplaceReport& report = reflector.lastReplaceReport();
    CHECK_EQ(report.synced, 2u);
    CHECK_EQ(report.tombstones, 1u);
    CHECK_EQ(report.tombstone_keys.size(), 1u);
    CHECK_EQ(report.tombstone_keys[0], (ObjectKey{"ns", "c"}));
    CHECK_EQ(reflector.stats().tombstones_synthesized, 1u);

    // Consumer drains the Replace stream and runs finalizer cleanup for tombstones.
    FinalizerSink finalizers;
    std::vector<Delta> rebuild_stream;
    PopCallback cleanup_callback = [&](const Deltas& batch) -> ProcessResult {
        for (const Delta& delta : batch) {
            cache.applyDelta(delta);
            rebuild_stream.push_back(delta);
            if (delta.isTombstone()) {
                finalizers.cleanup(delta);
            }
        }
        return ProcessResult::success();
    };
    while (true) {
        PopOutcome outcome = fifo.popOnce(cleanup_callback);
        if (outcome.kind == PopOutcome::Kind::Empty) {
            break;
        }
        CHECK(outcome.kind == PopOutcome::Kind::Popped);
    }

    // C is gone from the cache and its finalizer cleanup ran exactly once.
    CHECK_EQ(cache.size(), 2u);
    CHECK(!cache.get(ObjectKey{"ns", "c"}).has_value());
    CHECK_EQ(finalizers.cleaned.size(), 1u);
    CHECK_EQ(finalizers.cleaned[0], (ObjectKey{"ns", "c"}));

    // Replace queue order follows snapshot order for Syncs, then cache-diff
    // tombstones: A Sync, B Sync, C DeletedFinalStateUnknown.
    CHECK_EQ(rebuild_stream.size(), 3u);
    CHECK_EQ(rebuild_stream[0].type, DeltaType::Sync);
    CHECK_EQ(rebuild_stream[0].object.key, (ObjectKey{"ns", "a"}));
    CHECK_EQ(rebuild_stream[1].type, DeltaType::Sync);
    CHECK_EQ(rebuild_stream[1].object.key, (ObjectKey{"ns", "b"}));

    const Delta& tombstone = rebuild_stream[2];
    CHECK_EQ(tombstone.type, DeltaType::Deleted);
    CHECK(tombstone.finalStateUnknown);
    CHECK(tombstone.isTombstone());
    CHECK_EQ(tombstone.object.key, (ObjectKey{"ns", "c"}));
    // Last known state from before the disconnect is preserved for cleanup.
    CHECK_EQ(tombstone.object.rv, std::string("1"));
    CHECK_EQ(tombstone.object.payload, std::string("spec-c-v1"));

    // No pending work remains after the drain.
    CHECK_EQ(fifo.pendingKeyCount(), 0u);
    CHECK_EQ(fifo.queueLength(), 0u);
}

TEST_CASE(reflector_run_loop_recovers_from_410_end_to_end) {
    ScriptedListerWatcher lister_watcher;
    ObjectCache cache;
    DeltaFIFO fifo(defaultKeyFunc, &cache);
    ReflectorOptions options;
    options.max_epochs = 2;
    Reflector reflector(lister_watcher, fifo, options);

    ObjectKey key_a{"ns", "a"};
    ObjectKey key_b{"ns", "b"};
    ObjectKey key_c{"ns", "c"};

    ListSnapshot list_one;
    list_one.resource_version = "1";
    list_one.objects = {
        makeNS("ns", "a", "1"),
        makeNS("ns", "b", "1"),
        makeNS("ns", "c", "1"),
    };
    lister_watcher.lists.push_back(list_one);

    // The local cache is already warm from earlier consumption.
    cache.replaceAll(list_one.objects);

    auto watch_one = std::make_unique<ScriptedWatchSource>();
    WatchEvent modified_a;
    modified_a.type = EventType::Modified;
    modified_a.object = makeNS("ns", "a", "2");
    modified_a.rv = "2";
    watch_one->events.push_back(modified_a);
    watch_one->terminal.code = 410;
    watch_one->terminal.message = "expired";
    lister_watcher.watches.push_back(std::move(watch_one));

    ListSnapshot list_two;
    list_two.resource_version = "20";
    list_two.objects = {makeNS("ns", "a", "2"), makeNS("ns", "b", "1")};
    lister_watcher.lists.push_back(list_two);

    auto watch_two = std::make_unique<ScriptedWatchSource>();
    WatchEvent bookmark;
    bookmark.type = EventType::Bookmark;
    bookmark.rv = "20";
    watch_two->events.push_back(bookmark);
    lister_watcher.watches.push_back(std::move(watch_two));

    StopToken stop;
    reflector.run(stop);

    CHECK_EQ(lister_watcher.list_calls, 2);
    CHECK_EQ(lister_watcher.watch_calls, 2);
    CHECK_EQ(reflector.stats().gone_reconnects, 1u);
    CHECK_EQ(reflector.stats().tombstones_synthesized, 1u);
    CHECK_EQ(reflector.lastResourceVersion(), std::string("20"));

    std::vector<Delta> stream = drainIntoCache(fifo, cache);

    bool found_c_tombstone = false;
    for (const Delta& delta : stream) {
        if (delta.isTombstone() && delta.object.key == key_c) {
            found_c_tombstone = true;
            CHECK_EQ(delta.object.rv, std::string("1"));
        }
    }
    CHECK(found_c_tombstone);
    CHECK_EQ(cache.size(), 2u);
    CHECK(!cache.get(key_c).has_value());
    CHECK(cache.get(key_a).has_value());
    CHECK(cache.get(key_b).has_value());
}

TEST_CASE(replace_without_known_objects_enqueues_sync_only) {
    DeltaFIFO fifo; // no knownObjects
    std::vector<Object> snapshot = {makeObj("a", "1"), makeObj("b", "1")};
    ReplaceReport report = fifo.replace(snapshot, "1");
    CHECK_EQ(report.synced, 2u);
    CHECK_EQ(report.tombstones, 0u);
    CHECK_EQ(fifo.queueLength(), 2u);
    CHECK_EQ(fifo.deltasForKey(ObjectKey{"", "a"}).size(), 1u);
    CHECK_EQ(fifo.deltasForKey(ObjectKey{"", "a"})[0].type, DeltaType::Sync);
}
