#include "fakes.hpp"
#include "test_harness.hpp"

#include "gsb/cp/delta_fifo.hpp"
#include "gsb/cp/resync_loop.hpp"
#include "gsb/cp/store.hpp"

#include <chrono>
#include <thread>

using namespace gsb::cp;
using namespace gsb::cp::test_support;

namespace {

const ObjectKey key_a{"ns", "a"};
const ObjectKey key_b{"ns", "b"};
const ObjectKey key_c{"ns", "c"};

ProcessResult drainSuccess(const Deltas&) { return ProcessResult::success(); }

} // namespace

TEST_CASE(resync_injects_sync_only_for_cached_keys_without_pending_deltas) {
    ObjectCache cache;
    cache.upsert(makeNS("ns", "a", "1"));
    cache.upsert(makeNS("ns", "b", "1"));
    cache.upsert(makeNS("ns", "c", "1"));

    DeltaFIFO fifo(defaultKeyFunc, &cache);

    // A already carries a queued realtime update: periodic Resync must not add
    // a competing Sync for it.
    fifo.update(makeNS("ns", "a", "2"));
    CHECK(fifo.hasPendingKey(key_a));

    fifo.resync();

    std::vector<Delta> a_deltas = fifo.deltasForKey(key_a);
    CHECK_EQ(a_deltas.size(), 1u);
    CHECK_EQ(a_deltas[0].type, DeltaType::Updated);
    CHECK_EQ(a_deltas[0].object.rv, std::string("2"));

    std::vector<Delta> b_deltas = fifo.deltasForKey(key_b);
    CHECK_EQ(b_deltas.size(), 1u);
    CHECK_EQ(b_deltas[0].type, DeltaType::Sync);
    CHECK_EQ(b_deltas[0].object.rv, std::string("1"));

    std::vector<Delta> c_deltas = fifo.deltasForKey(key_c);
    CHECK_EQ(c_deltas.size(), 1u);
    CHECK_EQ(c_deltas[0].type, DeltaType::Sync);

    // Global FIFO order keeps the pre-existing A first, then cache-order B, C.
    CHECK_EQ(fifo.queueKeys(), (std::vector<ObjectKey>{key_a, key_b, key_c}));
    CHECK_EQ(fifo.queueLength(), 3u);

    // A second periodic tick finds every cached key already pending and injects
    // nothing: no duplicate Sync accumulation.
    fifo.resync();
    fifo.resync();
    CHECK_EQ(fifo.deltasForKey(key_a).size(), 1u);
    CHECK_EQ(fifo.deltasForKey(key_b).size(), 1u);
    CHECK_EQ(fifo.deltasForKey(key_c).size(), 1u);
    CHECK_EQ(fifo.queueLength(), 3u);
    CHECK_EQ(fifo.totalDeltaCount(), 3u);

    // After the consumer drains the queue, a later tick re-injects Sync for all
    // idle cached keys (one fresh resync slice per key).
    while (fifo.popOnce(drainSuccess).kind == PopOutcome::Kind::Popped) {
    }
    CHECK_EQ(fifo.pendingKeyCount(), 0u);

    fifo.resync();
    CHECK_EQ(fifo.queueLength(), 3u);
    for (const ObjectKey& key : {key_a, key_b, key_c}) {
        std::vector<Delta> deltas = fifo.deltasForKey(key);
        CHECK_EQ(deltas.size(), 1u);
        CHECK_EQ(deltas[0].type, DeltaType::Sync);
    }
}

TEST_CASE(resync_ignores_keys_absent_from_cache_and_without_lister) {
    ObjectCache cache;
    cache.upsert(makeNS("ns", "a", "1"));

    DeltaFIFO fifo(defaultKeyFunc, &cache);
    // A realtime delta for a key that is not (yet) in the cache is still queued.
    fifo.add(makeNS("ns", "ghost", "1"));

    fifo.resync();

    // Only the cached idle key A receives Sync; the queued ghost is untouched.
    CHECK_EQ(fifo.deltasForKey(key_a).size(), 1u);
    CHECK_EQ(fifo.deltasForKey(key_a)[0].type, DeltaType::Sync);
    CHECK_EQ(fifo.deltasForKey(ObjectKey{"ns", "ghost"}).size(), 1u);
    CHECK_EQ(fifo.deltasForKey(ObjectKey{"ns", "ghost"})[0].type, DeltaType::Added);

    DeltaFIFO no_lister;
    no_lister.resync();
    CHECK_EQ(no_lister.pendingKeyCount(), 0u);
}

TEST_CASE(resync_loop_periodic_ticks_never_duplicate_pending_syncs) {
    ObjectCache cache;
    cache.upsert(makeNS("ns", "a", "1"));
    cache.upsert(makeNS("ns", "b", "1"));

    DeltaFIFO fifo(defaultKeyFunc, &cache);
    ResyncLoop loop(fifo, std::chrono::milliseconds(5));

    loop.start();
    CHECK(loop.running());

    // Wait for several ticks; the dedup invariant holds regardless of timing.
    for (int waited_ms = 0; loop.tickCount() < 3 && waited_ms < 5000; waited_ms += 10) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    CHECK(loop.tickCount() >= 3);
    loop.stop();
    CHECK(!loop.running());

    // Nothing was popped, so each cached key has exactly one Sync despite many
    // periodic ticks.
    CHECK_EQ(fifo.deltasForKey(key_a).size(), 1u);
    CHECK_EQ(fifo.deltasForKey(key_a)[0].type, DeltaType::Sync);
    CHECK_EQ(fifo.deltasForKey(key_b).size(), 1u);
    CHECK_EQ(fifo.deltasForKey(key_b)[0].type, DeltaType::Sync);
    CHECK_EQ(fifo.queueLength(), 2u);

    // stop() is idempotent and the destructor must not double-join.
    loop.stop();
}
