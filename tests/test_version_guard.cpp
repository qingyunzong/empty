#include "fakes.hpp"
#include "test_harness.hpp"

#include "gsb/cp/delta_fifo.hpp"
#include "gsb/cp/reflector.hpp"
#include "gsb/cp/store.hpp"
#include "gsb/cp/version.hpp"

using namespace gsb::cp;
using namespace gsb::cp::test_support;

TEST_CASE(resource_version_compare_is_numeric_and_deterministic) {
    CHECK_EQ(compareResourceVersion("1", "2"), -1);
    CHECK_EQ(compareResourceVersion("9", "10"), -1);
    CHECK_EQ(compareResourceVersion("10", "9"), 1);
    CHECK_EQ(compareResourceVersion("100", "99"), 1);
    CHECK_EQ(compareResourceVersion("001", "1"), 0);
    CHECK_EQ(compareResourceVersion("7", "7"), 0);
    CHECK(resourceVersionNewer("12", "11"));
    CHECK(!resourceVersionNewer("3", "4"));

    VersionGuard guard("5");
    CHECK(guard.accept("6"));
    CHECK_EQ(guard.highWater(), std::string("6"));
    CHECK(!guard.accept("4"));
    CHECK_EQ(guard.highWater(), std::string("6")); // rejected rollback leaves checkpoint
    CHECK(guard.accept("6"));                      // equal revision = duplicate replay

    VersionGuard fresh;
    CHECK(fresh.accept("3"));
    CHECK_EQ(fresh.highWater(), std::string("3"));
    CHECK(fresh.accept("")); // unversioned event passes
}

TEST_CASE(reflector_rejects_stale_rollback_events) {
    ScriptedListerWatcher lister_watcher;
    ObjectCache cache;
    DeltaFIFO fifo(defaultKeyFunc, &cache);
    Reflector reflector(lister_watcher, fifo);

    ListSnapshot baseline;
    baseline.resource_version = "10";
    baseline.objects.push_back(makeNS("ns", "a", "10"));
    lister_watcher.lists.push_back(baseline);

    reflector.bootstrap();
    CHECK_EQ(reflector.lastResourceVersion(), std::string("10"));

    WatchEvent modified_a;
    modified_a.type = EventType::Modified;
    modified_a.object = makeNS("ns", "a", "11", "state-a-v11");
    modified_a.rv = "11";
    IngestResult accepted = reflector.ingest(modified_a);
    CHECK(accepted.status == IngestResult::Status::Accepted);
    CHECK_EQ(reflector.stats().watch_events_accepted, 1u);

    WatchEvent bookmark;
    bookmark.type = EventType::Bookmark;
    bookmark.rv = "12";
    IngestResult bookmark_result = reflector.ingest(bookmark);
    CHECK(bookmark_result.status == IngestResult::Status::Bookmark);
    CHECK_EQ(reflector.lastResourceVersion(), std::string("12"));
    CHECK_EQ(reflector.stats().bookmarks, 1u);

    // Strict rollback: revision 9 is older than the bookmark checkpoint 12.
    WatchEvent stale;
    stale.type = EventType::Modified;
    stale.object = makeNS("ns", "a", "9", "REGRESSION");
    stale.rv = "9";
    IngestResult stale_result = reflector.ingest(stale);
    CHECK(stale_result.status == IngestResult::Status::StaleRejected);
    CHECK_EQ(reflector.stats().stale_rejected, 1u);

    // Revision 10 is also behind the current high-water mark 12.
    WatchEvent stale_dup;
    stale_dup.type = EventType::Deleted;
    stale_dup.object = makeNS("ns", "a", "10");
    stale_dup.rv = "10";
    CHECK(reflector.ingest(stale_dup).status == IngestResult::Status::StaleRejected);
    CHECK_EQ(reflector.stats().stale_rejected, 2u);

    // Numeric crossing at digit width: "100" must advance past "12".
    WatchEvent added_b;
    added_b.type = EventType::Added;
    added_b.object = makeNS("ns", "b", "100");
    added_b.rv = "100";
    CHECK(reflector.ingest(added_b).status == IngestResult::Status::Accepted);
    CHECK_EQ(reflector.lastResourceVersion(), std::string("100"));

    // The stale events never reached the FIFO: key a has only the List Sync
    // and the accepted Modified@11 (no Deleted@10 / Modified@9 regression).
    std::vector<Delta> a_deltas = fifo.deltasForKey(ObjectKey{"ns", "a"});
    CHECK_EQ(a_deltas.size(), 2u);
    CHECK_EQ(a_deltas[0].type, DeltaType::Sync);
    CHECK_EQ(a_deltas[0].object.rv, std::string("10"));
    CHECK_EQ(a_deltas[1].type, DeltaType::Updated);
    CHECK_EQ(a_deltas[1].object.rv, std::string("11"));
    CHECK_EQ(a_deltas[1].object.payload, std::string("state-a-v11"));

    std::vector<Delta> b_deltas = fifo.deltasForKey(ObjectKey{"ns", "b"});
    CHECK_EQ(b_deltas.size(), 1u);
    CHECK_EQ(b_deltas[0].type, DeltaType::Added);
    CHECK_EQ(b_deltas[0].object.rv, std::string("100"));
}
