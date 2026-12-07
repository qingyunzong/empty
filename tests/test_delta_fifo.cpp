#include "fakes.hpp"
#include "test_harness.hpp"

#include "gsb/cp/delta_fifo.hpp"
#include "gsb/cp/store.hpp"

#include <atomic>
#include <thread>

using namespace gsb::cp;
using namespace gsb::cp::test_support;

namespace {

const ObjectKey key_a{"ns", "a"};
const ObjectKey key_b{"ns", "b"};
const ObjectKey key_c{"ns", "c"};

PopCallback captureBatch(std::vector<Deltas>& batches) {
    return [&batches](const Deltas& batch) -> ProcessResult {
        batches.push_back(batch);
        return ProcessResult::success();
    };
}

} // namespace

TEST_CASE(fifo_preserves_cross_key_fifo_and_per_key_slice_order) {
    ObjectCache cache;
    DeltaFIFO fifo(defaultKeyFunc, &cache);

    fifo.add(makeNS("ns", "a", "1"));
    fifo.add(makeNS("ns", "b", "1"));
    fifo.update(makeNS("ns", "a", "2"));
    fifo.add(makeNS("ns", "c", "1"));

    CHECK_EQ(fifo.queueKeys(), (std::vector<ObjectKey>{key_a, key_b, key_c}));
    CHECK_EQ(fifo.pendingKeyCount(), 3u);
    CHECK_EQ(fifo.totalDeltaCount(), 4u);

    std::vector<Deltas> batches;
    PopCallback callback = captureBatch(batches);

    PopOutcome first = fifo.popOnce(callback);
    CHECK(first.kind == PopOutcome::Kind::Popped);
    CHECK_EQ(first.key, key_a);
    CHECK_EQ(batches.size(), 1u);
    CHECK_EQ(batches[0].size(), 2u);
    CHECK_EQ(batches[0][0].type, DeltaType::Added);
    CHECK_EQ(batches[0][0].object.rv, std::string("1"));
    CHECK_EQ(batches[0][1].type, DeltaType::Updated);
    CHECK_EQ(batches[0][1].object.rv, std::string("2"));

    PopOutcome second = fifo.popOnce(callback);
    CHECK(second.kind == PopOutcome::Kind::Popped);
    CHECK_EQ(second.key, key_b);
    CHECK_EQ(batches[1].size(), 1u);
    CHECK_EQ(batches[1][0].type, DeltaType::Added);

    PopOutcome third = fifo.popOnce(callback);
    CHECK(third.kind == PopOutcome::Kind::Popped);
    CHECK_EQ(third.key, key_c);

    PopOutcome empty = fifo.popOnce(callback);
    CHECK(empty.kind == PopOutcome::Kind::Empty);
    CHECK_EQ(batches.size(), 3u);
    CHECK_EQ(fifo.queueLength(), 0u);
}

TEST_CASE(fifo_compresses_consecutive_deleted_keeping_latest_state) {
    DeltaFIFO fifo;
    fifo.remove(makeNS("ns", "a", "5", "delete-state-5"));
    fifo.remove(makeNS("ns", "a", "6", "delete-state-6"));
    fifo.remove(makeNS("ns", "a", "7", "delete-state-7"));

    std::vector<Delta> deltas = fifo.deltasForKey(key_a);
    CHECK_EQ(deltas.size(), 1u);
    CHECK_EQ(deltas[0].type, DeltaType::Deleted);
    CHECK(!deltas[0].finalStateUnknown);
    CHECK_EQ(deltas[0].object.rv, std::string("7"));
    CHECK_EQ(deltas[0].object.payload, std::string("delete-state-7"));

    DeltaFIFO mixed;
    mixed.add(makeObj("a", "1", "created"));
    mixed.remove(makeObj("a", "2", "deleted-2"));
    mixed.remove(makeObj("a", "3", "deleted-3"));
    std::vector<Delta> mixed_deltas = mixed.deltasForKey(ObjectKey{"", "a"});
    CHECK_EQ(mixed_deltas.size(), 2u);
    CHECK_EQ(mixed_deltas[0].type, DeltaType::Added);
    CHECK_EQ(mixed_deltas[0].object.payload, std::string("created"));
    CHECK_EQ(mixed_deltas[1].type, DeltaType::Deleted);
    CHECK_EQ(mixed_deltas[1].object.rv, std::string("3"));
    CHECK_EQ(mixed_deltas[1].object.payload, std::string("deleted-3"));

    // Compression is also applied to the retry-merge boundary.
    Deltas boundary;
    boundary.push_back(Delta{DeltaType::Deleted, makeObj("a", "1"), false, 1});
    boundary.push_back(Delta{DeltaType::Deleted, makeObj("a", "2"), false, 2});
    boundary.push_back(Delta{DeltaType::Updated, makeObj("a", "3"), false, 3});
    boundary.push_back(Delta{DeltaType::Deleted, makeObj("a", "4"), false, 4});
    boundary.push_back(Delta{DeltaType::Deleted, makeObj("a", "5"), true, 5});
    Deltas compressed = DeltaFIFO::compressConsecutiveDeletes(std::move(boundary));
    CHECK_EQ(compressed.size(), 3u);
    CHECK_EQ(compressed[0].type, DeltaType::Deleted);
    CHECK_EQ(compressed[0].object.rv, std::string("2"));
    CHECK_EQ(compressed[1].type, DeltaType::Updated);
    CHECK_EQ(compressed[2].type, DeltaType::Deleted);
    CHECK(compressed[2].finalStateUnknown);
    CHECK_EQ(compressed[2].object.rv, std::string("5"));
}

TEST_CASE(pop_failure_requeues_batch_and_preserves_concurrent_increments) {
    DeltaFIFO fifo;
    fifo.add(makeObj("a", "1", "state-1"));

    // The failing callback simulates an increment arriving concurrently while
    // it owns the popped batch: it pushes the newer update re-entrantly and
    // then reports failure.
    PopCallback failing_callback = [&](const Deltas& batch) -> ProcessResult {
        CHECK_EQ(batch.size(), 1u);
        CHECK_EQ(batch[0].type, DeltaType::Added);
        CHECK_EQ(batch[0].object.rv, std::string("1"));
        fifo.update(makeObj("a", "2", "state-2-concurrent"));
        return ProcessResult::failure("reconcile callback failed");
    };

    PopOutcome retried = fifo.popOnce(failing_callback);
    CHECK(retried.kind == PopOutcome::Kind::Retried);
    CHECK_EQ(retried.key, (ObjectKey{"", "a"}));
    CHECK_EQ(retried.error, std::string("reconcile callback failed"));

    // The failed key is back at the front of the queue with a merged slice.
    CHECK(fifo.hasPendingKey(ObjectKey{"", "a"}));
    CHECK_EQ(fifo.queueKeys(), (std::vector<ObjectKey>{ObjectKey{"", "a"}}));

    Deltas merged;
    PopCallback capturing = [&](const Deltas& batch) -> ProcessResult {
        merged = batch;
        return ProcessResult::success();
    };
    PopOutcome replayed = fifo.popOnce(capturing);
    CHECK(replayed.kind == PopOutcome::Kind::Popped);

    // Order fidelity: the failed batch (oldest) is replayed first, followed by
    // every increment that arrived during the callback (newest).
    CHECK_EQ(merged.size(), 2u);
    CHECK_EQ(merged[0].type, DeltaType::Added);
    CHECK_EQ(merged[0].object.rv, std::string("1"));
    CHECK_EQ(merged[0].object.payload, std::string("state-1"));
    CHECK_EQ(merged[1].type, DeltaType::Updated);
    CHECK_EQ(merged[1].object.rv, std::string("2"));
    CHECK_EQ(merged[1].object.payload, std::string("state-2-concurrent"));

    CHECK_EQ(fifo.popOnce(capturing).kind, PopOutcome::Kind::Empty);
    CHECK_EQ(fifo.pendingKeyCount(), 0u);
}

TEST_CASE(pop_callback_exception_is_treated_as_retryable_failure) {
    DeltaFIFO fifo;
    fifo.add(makeObj("a", "1"));

    PopCallback throwing = [](const Deltas&) -> ProcessResult {
        throw std::runtime_error("handler exploded");
    };
    PopOutcome outcome = fifo.popOnce(throwing);
    CHECK(outcome.kind == PopOutcome::Kind::Retried);
    CHECK(outcome.error.find("handler exploded") != std::string::npos);

    PopCallback ok = [](const Deltas&) { return ProcessResult::success(); };
    CHECK(fifo.popOnce(ok).kind == PopOutcome::Kind::Popped);
    CHECK_EQ(fifo.pendingKeyCount(), 0u);
}

TEST_CASE(pop_retry_with_real_thread_concurrent_arrival_is_faithful) {
    DeltaFIFO fifo;
    fifo.add(makeObj("a", "1", "thread-state-1"));

    Gate callback_entered;
    Gate release_callback;
    PopOutcome worker_outcome;

    std::thread consumer([&] {
        PopCallback gated_failing = [&](const Deltas& batch) -> ProcessResult {
            CHECK_EQ(batch.size(), 1u);
            CHECK_EQ(batch[0].object.rv, std::string("1"));
            callback_entered.open();
            release_callback.waitUntilOpen();
            return ProcessResult::failure("threaded handler failure");
        };
        worker_outcome = fifo.pop(gated_failing);
    });

    CHECK(callback_entered.waitUntilOpen());
    // The Pop lock has been released and the batch detached; a real concurrent
    // producer now appends a newer increment.
    fifo.update(makeObj("a", "2", "thread-state-2"));
    release_callback.open();
    consumer.join();

    CHECK(worker_outcome.kind == PopOutcome::Kind::Retried);
    CHECK_EQ(worker_outcome.error, std::string("threaded handler failure"));

    Deltas merged;
    PopCallback capture = [&](const Deltas& batch) -> ProcessResult {
        merged = batch;
        return ProcessResult::success();
    };
    PopOutcome replay = fifo.popOnce(capture);
    CHECK(replay.kind == PopOutcome::Kind::Popped);
    CHECK_EQ(merged.size(), 2u);
    CHECK_EQ(merged[0].object.rv, std::string("1"));
    CHECK_EQ(merged[0].object.payload, std::string("thread-state-1"));
    CHECK_EQ(merged[1].type, DeltaType::Updated);
    CHECK_EQ(merged[1].object.rv, std::string("2"));
    CHECK_EQ(merged[1].object.payload, std::string("thread-state-2"));
    CHECK_EQ(fifo.pendingKeyCount(), 0u);
}

TEST_CASE(successful_pop_preserves_increments_arriving_during_callback) {
    DeltaFIFO fifo;
    fifo.add(makeObj("a", "1"));

    Gate entered;
    Gate release;
    std::thread consumer([&] {
        PopCallback gated_ok = [&](const Deltas&) -> ProcessResult {
            entered.open();
            release.waitUntilOpen();
            return ProcessResult::success();
        };
        fifo.pop(gated_ok);
    });

    CHECK(entered.waitUntilOpen());
    fifo.update(makeObj("a", "2"));
    release.open();
    consumer.join();

    Deltas next_batch;
    PopCallback capture = [&](const Deltas& batch) -> ProcessResult {
        next_batch = batch;
        return ProcessResult::success();
    };
    PopOutcome next = fifo.popOnce(capture);
    CHECK(next.kind == PopOutcome::Kind::Popped);
    CHECK_EQ(next_batch.size(), 1u);
    CHECK_EQ(next_batch[0].type, DeltaType::Updated);
    CHECK_EQ(next_batch[0].object.rv, std::string("2"));
    CHECK_EQ(fifo.pendingKeyCount(), 0u);
}

TEST_CASE(blocking_pop_returns_stopped_when_token_already_signaled) {
    DeltaFIFO fifo;
    StopToken stop;
    stop.stop();

    PopCallback callback = [](const Deltas&) -> ProcessResult {
        return ProcessResult::success();
    };
    PopOutcome outcome = fifo.pop(callback, &stop);
    CHECK(outcome.kind == PopOutcome::Kind::Stopped);

    // close() on an empty FIFO makes a blocking pop return Kind::Closed.
    DeltaFIFO other;
    other.close();
    PopOutcome closed = other.pop(callback);
    CHECK(closed.kind == PopOutcome::Kind::Closed);
}
