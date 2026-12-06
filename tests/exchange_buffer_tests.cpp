#include "gsb/exchange/exchange_buffer.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <iostream>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

using namespace gsb::exchange;
using namespace std::chrono_literals;

namespace {

std::atomic<int> g_check_count{0};
std::atomic<int> g_check_failures{0};

#define CHECK(condition)                                                                          \
    do {                                                                                          \
        ++g_check_count;                                                                         \
        if (!(condition)) {                                                                      \
            ++g_check_failures;                                                                  \
            std::cerr << "CHECK failed: " #condition << " at " << __FILE__ << ':' << __LINE__   \
                      << '\n';                                                                    \
        }                                                                                        \
    } while (false)

#define REQUIRE(condition)                                                                        \
    do {                                                                                          \
        if (!(condition)) {                                                                      \
            std::cerr << "REQUIRE failed: " #condition << " at " << __FILE__ << ':' << __LINE__ \
                      << '\n';                                                                    \
            std::abort();                                                                         \
        }                                                                                        \
    } while (false)

std::vector<std::uint8_t> make_payload(std::size_t size) {
    std::vector<std::uint8_t> payload(size);
    const std::uint8_t fill = static_cast<std::uint8_t>(size & static_cast<std::size_t>(0xffU));
    std::fill(payload.begin(), payload.end(), fill);
    return payload;
}

bool verify_payload(const SerializedPage& page) {
    const std::vector<std::uint8_t>& payload = page.payload();
    const std::uint8_t expected =
        static_cast<std::uint8_t>(payload.size() & static_cast<std::size_t>(0xffU));
    return std::all_of(payload.begin(), payload.end(), [expected](std::uint8_t byte) {
        return byte == expected;
    });
}

bool same_page_payload(const SerializedPage& left, const SerializedPage& right) {
    return left.sequence() == right.sequence() && left.partition() == right.partition() &&
           left.payload().size() == right.payload().size() &&
           std::equal(left.payload().begin(), left.payload().end(), right.payload().begin());
}

const PageSnapshot* find_page(const std::vector<PageSnapshot>& pages, std::uint64_t sequence) {
    for (const PageSnapshot& page : pages) {
        if (page.sequence == sequence) {
            return &page;
        }
    }
    return nullptr;
}

template <typename Predicate>
bool wait_until(Predicate predicate, std::chrono::milliseconds timeout = 2000ms) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        if (predicate()) {
            return true;
        }
        std::this_thread::sleep_for(5ms);
    }
    return predicate();
}

BackpressureEvent require_event(ExchangeBuffer& buffer, BackpressureEventType expected_type) {
    BackpressureEvent event;
    REQUIRE(buffer.WaitForBackpressureEvent(2000ms, event));
    REQUIRE(event.type == expected_type);
    return event;
}

void test_broadcast_slow_consumer_backpressure() {
    BufferConfig config{128U, 64U};
    ExchangeBuffer buffer(ExchangeMode::Broadcast, config);

    REQUIRE(buffer.AddConsumer("fast"));
    REQUIRE(buffer.AddConsumer("slow"));

    for (std::uint64_t sequence = 1; sequence <= 4; ++sequence) {
        (void)sequence;
        REQUIRE(buffer.Push(0, make_payload(32U)) == PushStatus::Ok);
    }

    std::future<PushStatus> blocked_push = buffer.PushAsync(0, make_payload(32U));
    const BackpressureEvent blocked_event =
        require_event(buffer, BackpressureEventType::Blocked);
    CHECK(blocked_event.buffered_bytes == 128U);
    CHECK(blocked_event.limit_bytes == 128U);
    CHECK(blocked_event.resume_watermark_bytes == 64U);
    CHECK(blocked_event.pending_producers == 1U);
    CHECK(blocked_push.wait_for(50ms) == std::future_status::timeout);
    CHECK(buffer.stats().backpressure_active);
    CHECK(buffer.stats().buffered_bytes == 128U);

    PullResult fast_batch = buffer.Get("fast", 0, 128U);
    REQUIRE(fast_batch.status == PullStatus::Ok);
    REQUIRE(fast_batch.pages.size() == 4U);
    CHECK(fast_batch.token == 4U);
    CHECK(fast_batch.bytes == 128U);
    for (const SerializedPage& page : fast_batch.pages) {
        CHECK(verify_payload(page));
    }

    std::vector<PageSnapshot> snapshots = buffer.snapshot_pages();
    for (std::uint64_t sequence = 1; sequence <= 4; ++sequence) {
        const PageSnapshot* page = find_page(snapshots, sequence);
        REQUIRE(page != nullptr);
        CHECK(page->ref_count == 2U);
    }

    REQUIRE(buffer.Ack("fast", 4U) == PullStatus::Ok);
    snapshots = buffer.snapshot_pages();
    for (std::uint64_t sequence = 1; sequence <= 4; ++sequence) {
        const PageSnapshot* page = find_page(snapshots, sequence);
        REQUIRE(page != nullptr);
        CHECK(page->ref_count == 1U);
    }
    CHECK(buffer.stats().buffered_bytes == 128U);

    PullResult slow_batch = buffer.Get("slow", 0, 128U);
    REQUIRE(slow_batch.status == PullStatus::Ok);
    REQUIRE(slow_batch.pages.size() == 4U);
    CHECK(slow_batch.token == 4U);
    CHECK(slow_batch.bytes == 128U);
    REQUIRE(buffer.Ack("slow", 4U) == PullStatus::Ok);

    const BackpressureEvent resumed_event =
        require_event(buffer, BackpressureEventType::Resumed);
    CHECK(resumed_event.buffered_bytes == 0U);
    CHECK(resumed_event.pending_producers == 1U);
    REQUIRE(blocked_push.wait_for(2000ms) == std::future_status::ready);
    CHECK(blocked_push.get() == PushStatus::Ok);

    BufferStats stats = buffer.stats();
    CHECK(stats.buffered_bytes == 32U);
    CHECK(stats.total_bytes_pushed == 160U);
    CHECK(stats.total_bytes_released == 128U);
    CHECK(stats.total_bytes_pushed ==
          stats.total_bytes_released + stats.buffered_bytes + stats.total_bytes_discarded);

    snapshots = buffer.snapshot_pages();
    const PageSnapshot* fifth_page = find_page(snapshots, 5U);
    REQUIRE(fifth_page != nullptr);
    CHECK(fifth_page->ref_count == 2U);

    REQUIRE(buffer.MarkNoMoreBuffers() == LifecycleStatus::Ok);

    PullResult fast_next = buffer.Get("fast", 4U, 128U);
    REQUIRE(fast_next.status == PullStatus::Ok);
    REQUIRE(fast_next.pages.size() == 1U);
    CHECK(fast_next.pages.front().sequence() == 5U);
    CHECK(fast_next.token == 5U);
    REQUIRE(buffer.Ack("fast", 5U) == PullStatus::Ok);

    PullResult slow_next = buffer.Get("slow", 4U, 128U);
    REQUIRE(slow_next.status == PullStatus::Ok);
    REQUIRE(slow_next.pages.size() == 1U);
    CHECK(slow_next.pages.front().sequence() == 5U);
    REQUIRE(buffer.Ack("slow", 5U) == PullStatus::Ok);

    REQUIRE(buffer.Finish() == LifecycleStatus::Ok);
    REQUIRE(buffer.WaitForFinished(2000ms));
    stats = buffer.stats();
    CHECK(stats.state == BufferState::Finished);
    CHECK(stats.buffered_bytes == 0U);
    CHECK(stats.total_pages_pushed == 5U);
    CHECK(stats.total_pages_released == 5U);
    CHECK(stats.total_bytes_pushed == stats.total_bytes_released);
}

void test_backpressure_callback_queue() {
    BufferConfig config{64U, 32U};
    ExchangeBuffer buffer(ExchangeMode::Broadcast, config);
    REQUIRE(buffer.AddConsumer("callback-consumer"));

    std::mutex callback_mutex;
    std::condition_variable callback_cv;
    std::vector<BackpressureEventType> event_types;
    buffer.SetBackpressureCallback([&](const BackpressureEvent& event) {
        std::lock_guard<std::mutex> lock(callback_mutex);
        event_types.push_back(event.type);
        callback_cv.notify_all();
    });

    REQUIRE(buffer.Push(0, make_payload(32U)) == PushStatus::Ok);
    REQUIRE(buffer.Push(0, make_payload(32U)) == PushStatus::Ok);
    std::future<PushStatus> blocked_push = buffer.PushAsync(0, make_payload(32U));

    {
        std::unique_lock<std::mutex> lock(callback_mutex);
        REQUIRE(callback_cv.wait_for(lock, 1000ms, [&] {
            return event_types.size() >= 1U;
        }));
        CHECK(event_types.front() == BackpressureEventType::Blocked);
    }

    PullResult batch = buffer.Get("callback-consumer", 0, 64U);
    REQUIRE(batch.status == PullStatus::Ok);
    REQUIRE(batch.pages.size() == 2U);
    REQUIRE(buffer.Ack("callback-consumer", 2U) == PullStatus::Ok);

    {
        std::unique_lock<std::mutex> lock(callback_mutex);
        REQUIRE(callback_cv.wait_for(lock, 1000ms, [&] {
            return event_types.size() >= 2U;
        }));
        CHECK(event_types[1] == BackpressureEventType::Resumed);
    }

    REQUIRE(blocked_push.wait_for(2000ms) == std::future_status::ready);
    CHECK(blocked_push.get() == PushStatus::Ok);

    PullResult next = buffer.Get("callback-consumer", 2U, 64U);
    REQUIRE(next.status == PullStatus::Ok);
    REQUIRE(next.pages.size() == 1U);
    CHECK(next.token == 3U);
    REQUIRE(buffer.Ack("callback-consumer", 3U) == PullStatus::Ok);
    REQUIRE(buffer.MarkNoMoreBuffers() == LifecycleStatus::Ok);
    REQUIRE(buffer.Finish() == LifecycleStatus::Ok);
    REQUIRE(buffer.WaitForFinished(2000ms));
}

void test_idempotent_network_retry() {
    BufferConfig config{4096U, 2048U};
    ExchangeBuffer buffer(ExchangeMode::Broadcast, config);
    REQUIRE(buffer.AddConsumer("retry-consumer"));

    REQUIRE(buffer.Push(0, make_payload(16U)) == PushStatus::Ok);
    REQUIRE(buffer.Push(0, make_payload(32U)) == PushStatus::Ok);
    REQUIRE(buffer.Push(0, make_payload(64U)) == PushStatus::Ok);

    PullResult first = buffer.Get("retry-consumer", 0, 128U);
    REQUIRE(first.status == PullStatus::Ok);
    REQUIRE(first.pages.size() == 3U);
    CHECK(first.token == 3U);
    CHECK(first.bytes == 112U);
    CHECK(first.pages[0].sequence() == 1U);
    CHECK(first.pages[1].sequence() == 2U);
    CHECK(first.pages[2].sequence() == 3U);

    for (int attempt = 0; attempt < 3; ++attempt) {
        PullResult retry = buffer.Get("retry-consumer", 0, 128U);
        REQUIRE(retry.status == PullStatus::Ok);
        CHECK(retry.replayed);
        CHECK(retry.pages.size() == first.pages.size());
        CHECK(retry.token == first.token);
        for (std::size_t index = 0; index < first.pages.size(); ++index) {
            CHECK(same_page_payload(first.pages[index], retry.pages[index]));
        }
    }

    std::vector<PageSnapshot> snapshots = buffer.snapshot_pages();
    for (std::uint64_t sequence = 1; sequence <= 3; ++sequence) {
        const PageSnapshot* page = find_page(snapshots, sequence);
        REQUIRE(page != nullptr);
        CHECK(page->ref_count == 1U);
    }

    REQUIRE(buffer.Ack("retry-consumer", 3U) == PullStatus::Ok);
    CHECK(buffer.snapshot_pages().empty());
    CHECK(buffer.stats().buffered_bytes == 0U);

    REQUIRE(buffer.Push(0, make_payload(20U)) == PushStatus::Ok);
    PullResult next_batch = buffer.Get("retry-consumer", 3U, 128U);
    REQUIRE(next_batch.status == PullStatus::Ok);
    REQUIRE(next_batch.pages.size() == 1U);
    CHECK(next_batch.pages.front().sequence() == 4U);
    CHECK(next_batch.token == 4U);
    CHECK(!next_batch.replayed);

    CHECK(buffer.Get("retry-consumer", 1000U, 128U).status == PullStatus::InvalidToken);
    CHECK(buffer.Ack("retry-consumer", 1000U) == PullStatus::InvalidToken);
    CHECK(buffer.Get("unknown-consumer", 0, 128U).status == PullStatus::UnknownConsumer);

    REQUIRE(buffer.Ack("retry-consumer", 4U) == PullStatus::Ok);
    REQUIRE(buffer.MarkNoMoreBuffers() == LifecycleStatus::Ok);
    REQUIRE(buffer.Finish() == LifecycleStatus::Ok);
    REQUIRE(buffer.WaitForFinished(2000ms));
}

void test_partitioned_routing_and_retry() {
    BufferConfig config{4096U, 2048U};
    ExchangeBuffer buffer(ExchangeMode::Partitioned, config);
    REQUIRE(buffer.AddConsumer("partition-zero", 0U));
    REQUIRE(buffer.AddConsumer("partition-one", 1U));
    CHECK(!buffer.AddConsumer("duplicate-partition-zero", 0U));

    REQUIRE(buffer.Push(0U, make_payload(10U)) == PushStatus::Ok);
    REQUIRE(buffer.Push(1U, make_payload(20U)) == PushStatus::Ok);
    REQUIRE(buffer.Push(0U, make_payload(30U)) == PushStatus::Ok);

    PullResult zero_batch = buffer.Get("partition-zero", 0U, 1024U);
    REQUIRE(zero_batch.status == PullStatus::Ok);
    REQUIRE(zero_batch.pages.size() == 2U);
    CHECK(zero_batch.pages[0].sequence() == 1U);
    CHECK(zero_batch.pages[1].sequence() == 3U);
    CHECK(zero_batch.token == 3U);

    PullResult replay = buffer.Get("partition-zero", 0U, 1024U);
    REQUIRE(replay.status == PullStatus::Ok);
    CHECK(replay.replayed);
    REQUIRE(replay.pages.size() == 2U);
    CHECK(replay.pages[0].sequence() == 1U);
    CHECK(replay.pages[1].sequence() == 3U);

    REQUIRE(buffer.Ack("partition-zero", 3U) == PullStatus::Ok);
    std::vector<PageSnapshot> snapshots = buffer.snapshot_pages();
    REQUIRE(snapshots.size() == 1U);
    CHECK(snapshots.front().sequence == 2U);
    CHECK(snapshots.front().partition == 1U);

    PullResult one_batch = buffer.Get("partition-one", 0U, 1024U);
    REQUIRE(one_batch.status == PullStatus::Ok);
    REQUIRE(one_batch.pages.size() == 1U);
    CHECK(one_batch.pages.front().sequence() == 2U);
    REQUIRE(buffer.Ack("partition-one", 2U) == PullStatus::Ok);

    REQUIRE(buffer.MarkNoMoreBuffers() == LifecycleStatus::Ok);
    REQUIRE(buffer.Finish() == LifecycleStatus::Ok);
    REQUIRE(buffer.WaitForFinished(2000ms));
    CHECK(buffer.stats().total_bytes_released == 60U);
}

void test_dynamic_broadcast_consumer() {
    BufferConfig config{4096U, 2048U};
    ExchangeBuffer buffer(ExchangeMode::Broadcast, config);
    REQUIRE(buffer.AddConsumer("early"));

    for (int index = 0; index < 3; ++index) {
        REQUIRE(buffer.Push(0, make_payload(10U)) == PushStatus::Ok);
    }

    PullResult early_batch = buffer.Get("early", 0U, 1024U);
    REQUIRE(early_batch.status == PullStatus::Ok);
    REQUIRE(early_batch.pages.size() == 3U);

    REQUIRE(buffer.AddConsumer("late"));
    std::vector<PageSnapshot> snapshots = buffer.snapshot_pages();
    REQUIRE(snapshots.size() == 3U);
    for (const PageSnapshot& page : snapshots) {
        CHECK(page.ref_count == 2U);
    }

    PullResult late_batch = buffer.Get("late", 0U, 1024U);
    REQUIRE(late_batch.status == PullStatus::Ok);
    REQUIRE(late_batch.pages.size() == 3U);
    for (std::size_t index = 0; index < early_batch.pages.size(); ++index) {
        CHECK(same_page_payload(early_batch.pages[index], late_batch.pages[index]));
    }

    REQUIRE(buffer.MarkNoMoreBuffers() == LifecycleStatus::Ok);
    CHECK(!buffer.AddConsumer("too-late"));

    REQUIRE(buffer.Ack("early", 3U) == PullStatus::Ok);
    REQUIRE(buffer.Ack("late", 3U) == PullStatus::Ok);
    REQUIRE(buffer.Finish() == LifecycleStatus::Ok);
    REQUIRE(buffer.WaitForFinished(2000ms));
}

void test_broadcast_retention_point_for_late_consumer() {
    BufferConfig config{4096U, 2048U};
    ExchangeBuffer buffer(ExchangeMode::Broadcast, config);
    REQUIRE(buffer.AddConsumer("early"));
    REQUIRE(buffer.Push(0, make_payload(10U)) == PushStatus::Ok);
    REQUIRE(buffer.Push(0, make_payload(10U)) == PushStatus::Ok);

    PullResult early = buffer.Get("early", 0U, 1024U);
    REQUIRE(early.pages.size() == 2U);
    REQUIRE(buffer.Ack("early", 2U) == PullStatus::Ok);
    REQUIRE(buffer.RemoveConsumer("early"));
    CHECK(buffer.snapshot_pages().empty());

    REQUIRE(buffer.AddConsumer("late-from-retention"));
    REQUIRE(buffer.Push(0, make_payload(10U)) == PushStatus::Ok);

    PullResult late = buffer.Get("late-from-retention", 0U, 1024U);
    REQUIRE(late.status == PullStatus::Ok);
    REQUIRE(late.pages.size() == 1U);
    CHECK(late.pages.front().sequence() == 3U);
    REQUIRE(buffer.Ack("late-from-retention", 3U) == PullStatus::Ok);

    REQUIRE(buffer.MarkNoMoreBuffers() == LifecycleStatus::Ok);
    REQUIRE(buffer.Finish() == LifecycleStatus::Ok);
    REQUIRE(buffer.WaitForFinished(2000ms));
}

void test_arbitrary_claim_and_retry() {
    BufferConfig config{4096U, 2048U};
    ExchangeBuffer buffer(ExchangeMode::Arbitrary, config);
    REQUIRE(buffer.AddConsumer("worker-one"));
    REQUIRE(buffer.AddConsumer("worker-two"));

    for (int index = 0; index < 4; ++index) {
        REQUIRE(buffer.Push(0, make_payload(10U)) == PushStatus::Ok);
    }

    PullResult first = buffer.Get("worker-one", 0U, 25U);
    REQUIRE(first.status == PullStatus::Ok);
    REQUIRE(first.pages.size() == 2U);
    CHECK(first.pages[0].sequence() == 1U);
    CHECK(first.pages[1].sequence() == 2U);

    PullResult second = buffer.Get("worker-two", 0U, 25U);
    REQUIRE(second.status == PullStatus::Ok);
    REQUIRE(second.pages.size() == 2U);
    CHECK(second.pages[0].sequence() == 3U);
    CHECK(second.pages[1].sequence() == 4U);

    std::vector<PageSnapshot> snapshots = buffer.snapshot_pages();
    const PageSnapshot* first_page = find_page(snapshots, 1U);
    REQUIRE(first_page != nullptr);
    CHECK(first_page->claimed);
    CHECK(first_page->owner == "worker-one");
    const PageSnapshot* third_page = find_page(snapshots, 3U);
    REQUIRE(third_page != nullptr);
    CHECK(third_page->owner == "worker-two");

    PullResult retry = buffer.Get("worker-one", 0U, 25U);
    REQUIRE(retry.status == PullStatus::Ok);
    CHECK(retry.replayed);
    REQUIRE(retry.pages.size() == 2U);

    REQUIRE(buffer.Ack("worker-one", 2U) == PullStatus::Ok);
    REQUIRE(buffer.Ack("worker-two", 4U) == PullStatus::Ok);
    CHECK(buffer.snapshot_pages().empty());

    REQUIRE(buffer.MarkNoMoreBuffers() == LifecycleStatus::Ok);
    REQUIRE(buffer.Finish() == LifecycleStatus::Ok);
    REQUIRE(buffer.WaitForFinished(2000ms));
}

void test_abort_wakes_blocked_producers_and_consumers() {
    BufferConfig config{64U, 32U};
    ExchangeBuffer buffer(ExchangeMode::Broadcast, config);
    REQUIRE(buffer.AddConsumer("abort-consumer"));
    REQUIRE(buffer.Push(0, make_payload(32U)) == PushStatus::Ok);
    REQUIRE(buffer.Push(0, make_payload(32U)) == PushStatus::Ok);

    std::future<PushStatus> async_producer = buffer.PushAsync(0, make_payload(32U));
    require_event(buffer, BackpressureEventType::Blocked);

    std::atomic<PushStatus> sync_producer_status{PushStatus::Ok};
    std::thread sync_producer([&] {
        sync_producer_status.store(buffer.Push(0, make_payload(32U)), std::memory_order_release);
    });
    REQUIRE(wait_until([&] { return buffer.stats().producer_queue_depth == 2U; }));
    CHECK(async_producer.wait_for(50ms) == std::future_status::timeout);

    ExchangeBuffer empty_buffer(ExchangeMode::Arbitrary);
    REQUIRE(empty_buffer.AddConsumer("waiting-consumer"));
    std::atomic<bool> consumer_done{false};
    PullResult blocked_consumer_result;
    std::thread blocked_consumer([&] {
        blocked_consumer_result = empty_buffer.Get("waiting-consumer", 0U, 1024U);
        consumer_done.store(true, std::memory_order_release);
    });
    REQUIRE(wait_until([&] { return !consumer_done.load(); }));
    std::this_thread::sleep_for(20ms);
    CHECK(!consumer_done.load());

    buffer.Abort("producer-and-buffer-abort");
    empty_buffer.Abort("consumer-abort");

    sync_producer.join();
    blocked_consumer.join();

    CHECK(sync_producer_status.load() == PushStatus::Aborted);
    REQUIRE(async_producer.wait_for(2000ms) == std::future_status::ready);
    CHECK(async_producer.get() == PushStatus::Aborted);
    CHECK(buffer.state() == BufferState::Aborted);
    CHECK(buffer.abort_reason() == "producer-and-buffer-abort");
    CHECK(consumer_done.load());
    CHECK(blocked_consumer_result.status == PullStatus::Aborted);
    CHECK(empty_buffer.state() == BufferState::Aborted);
}

void test_timeout_and_lifecycle_transitions() {
    ExchangeBuffer buffer(ExchangeMode::Arbitrary);
    REQUIRE(buffer.AddConsumer("timeout-consumer"));
    PullResult timed_out = buffer.GetFor("timeout-consumer", 0U, 1024U, 50ms);
    CHECK(timed_out.status == PullStatus::NoData);

    CHECK(buffer.Finish() == LifecycleStatus::InvalidState);
    CHECK(buffer.MarkNoMoreBuffers() == LifecycleStatus::Ok);
    CHECK(buffer.MarkNoMoreBuffers() == LifecycleStatus::Ok);
    CHECK(buffer.Finish() == LifecycleStatus::Ok);
    CHECK(buffer.state() == BufferState::Finished);
    CHECK(buffer.WaitForFinished(1000ms));

    PullResult after_finish = buffer.Get("timeout-consumer", 0U, 1024U);
    CHECK(after_finish.status == PullStatus::EndOfStream);
}

void test_get_token_advances_ack_and_completes_flush() {
    BufferConfig config{4096U, 2048U};
    ExchangeBuffer buffer(ExchangeMode::Broadcast, config);
    REQUIRE(buffer.AddConsumer("implicit-ack"));
    REQUIRE(buffer.Push(0, make_payload(37U)) == PushStatus::Ok);

    PullResult first = buffer.Get("implicit-ack", 0U, 1024U);
    REQUIRE(first.status == PullStatus::Ok);
    REQUIRE(first.pages.size() == 1U);
    CHECK(first.token == 1U);
    CHECK(buffer.stats().buffered_bytes == 37U);

    REQUIRE(buffer.MarkNoMoreBuffers() == LifecycleStatus::Ok);
    REQUIRE(buffer.Finish() == LifecycleStatus::Ok);
    CHECK(buffer.state() == BufferState::Flushing);

    // Passing the returned boundary token makes Get advance the contiguous
    // acknowledgment, release the page, and return end-of-stream.
    PullResult next = buffer.Get("implicit-ack", first.token, 1024U);
    CHECK(next.status == PullStatus::EndOfStream);
    CHECK(next.end_of_stream);
    CHECK(next.token == 1U);
    CHECK(buffer.WaitForFinished(2000ms));
    const BufferStats stats = buffer.stats();
    CHECK(stats.state == BufferState::Finished);
    CHECK(stats.buffered_bytes == 0U);
    CHECK(stats.total_bytes_released == 37U);
}

void test_high_concurrency_throughput_and_byte_conservation() {
    constexpr int kProducerCount = 4;
    constexpr int kPagesPerProducer = 128;
    constexpr int kConsumerCount = 8;
    constexpr std::size_t kPageBytes = 1024U;
    constexpr std::size_t kMaxBytes = 256U * 1024U;
    constexpr std::size_t kWatermarkBytes = 128U * 1024U;
    constexpr int kTotalPages = kProducerCount * kPagesPerProducer;
    constexpr std::uint64_t kTotalBytes =
        static_cast<std::uint64_t>(kTotalPages) * static_cast<std::uint64_t>(kPageBytes);

    BufferConfig config{kMaxBytes, kWatermarkBytes};
    ExchangeBuffer buffer(ExchangeMode::Arbitrary, config);
    for (int consumer = 0; consumer < kConsumerCount; ++consumer) {
        REQUIRE(buffer.AddConsumer("worker-" + std::to_string(consumer)));
    }

    std::atomic<std::uint64_t> pushed_bytes{0};
    std::atomic<std::uint64_t> delivered_bytes{0};
    std::atomic<int> producer_failures{0};
    std::atomic<int> consumer_failures{0};
    std::mutex seen_sequences_mutex;
    std::set<std::uint64_t> seen_sequences;

    std::vector<std::thread> consumers;
    consumers.reserve(static_cast<std::size_t>(kConsumerCount));
    for (int consumer = 0; consumer < kConsumerCount; ++consumer) {
        consumers.emplace_back([&, consumer] {
            const std::string consumer_id = "worker-" + std::to_string(consumer);
            std::uint64_t token = 0;
            while (true) {
                PullResult result = buffer.Get(consumer_id, token, 64U * 1024U);
                if (result.status == PullStatus::EndOfStream) {
                    break;
                }
                if (result.status != PullStatus::Ok || result.pages.empty()) {
                    ++consumer_failures;
                    std::cerr << "consumer " << consumer_id << " got status "
                              << static_cast<int>(result.status) << " message=" << result.message
                              << '\n';
                    break;
                }

                for (const SerializedPage& page : result.pages) {
                    if (!verify_payload(page)) {
                        ++consumer_failures;
                    }
                    std::lock_guard<std::mutex> lock(seen_sequences_mutex);
                    if (!seen_sequences.insert(page.sequence()).second) {
                        ++consumer_failures;
                        std::cerr << "duplicate page sequence " << page.sequence() << '\n';
                    }
                }

                delivered_bytes.fetch_add(result.bytes, std::memory_order_relaxed);
                token = result.token;
                if (buffer.Ack(consumer_id, token) != PullStatus::Ok) {
                    ++consumer_failures;
                    break;
                }
            }
        });
    }

    const auto start_time = std::chrono::steady_clock::now();
    std::vector<std::thread> producers;
    producers.reserve(static_cast<std::size_t>(kProducerCount));
    for (int producer = 0; producer < kProducerCount; ++producer) {
        producers.emplace_back([&, producer] {
            for (int page_index = 0; page_index < kPagesPerProducer; ++page_index) {
                PushStatus status = buffer.Push(
                    static_cast<std::uint32_t>(producer), make_payload(kPageBytes));
                if (status != PushStatus::Ok) {
                    ++producer_failures;
                    std::cerr << "producer " << producer << " failed with status "
                              << static_cast<int>(status) << '\n';
                    return;
                }
                pushed_bytes.fetch_add(static_cast<std::uint64_t>(kPageBytes),
                                       std::memory_order_relaxed);
            }
        });
    }

    for (std::thread& producer : producers) {
        producer.join();
    }
    CHECK(producer_failures.load() == 0);
    CHECK(pushed_bytes.load() == kTotalBytes);

    REQUIRE(buffer.MarkNoMoreBuffers() == LifecycleStatus::Ok);
    REQUIRE(buffer.Finish() == LifecycleStatus::Ok);

    for (std::thread& consumer : consumers) {
        consumer.join();
    }
    const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                std::chrono::steady_clock::now() - start_time)
                                .count();
    std::cout << "stress throughput: " << kTotalPages << " pages / " << kTotalBytes
              << " bytes in " << elapsed_ms << " ms\n";

    CHECK(consumer_failures.load() == 0);
    CHECK(seen_sequences.size() == static_cast<std::size_t>(kTotalPages));
    CHECK(delivered_bytes.load() == kTotalBytes);
    CHECK(buffer.WaitForFinished(5000ms));

    const BufferStats stats = buffer.stats();
    CHECK(stats.state == BufferState::Finished);
    CHECK(stats.buffered_bytes == 0U);
    CHECK(stats.total_pages_pushed == static_cast<std::uint64_t>(kTotalPages));
    CHECK(stats.total_bytes_pushed == kTotalBytes);
    CHECK(stats.total_pages_released == static_cast<std::uint64_t>(kTotalPages));
    CHECK(stats.total_bytes_released == kTotalBytes);
    CHECK(stats.total_bytes_discarded == 0U);
    CHECK(stats.total_bytes_pushed ==
          stats.total_bytes_released + stats.buffered_bytes + stats.total_bytes_discarded);
}

struct TestCase {
    const char* name;
    void (*function)();
};

const std::vector<TestCase> kTests = {
    {"broadcast_slow_consumer_backpressure", test_broadcast_slow_consumer_backpressure},
    {"backpressure_callback_queue", test_backpressure_callback_queue},
    {"idempotent_network_retry", test_idempotent_network_retry},
    {"partitioned_routing_and_retry", test_partitioned_routing_and_retry},
    {"dynamic_broadcast_consumer", test_dynamic_broadcast_consumer},
    {"broadcast_retention_point_for_late_consumer",
     test_broadcast_retention_point_for_late_consumer},
    {"arbitrary_claim_and_retry", test_arbitrary_claim_and_retry},
    {"abort_wakes_blocked_producers_and_consumers",
     test_abort_wakes_blocked_producers_and_consumers},
    {"timeout_and_lifecycle_transitions", test_timeout_and_lifecycle_transitions},
    {"get_token_advances_ack_and_completes_flush",
     test_get_token_advances_ack_and_completes_flush},
    {"high_concurrency_throughput_and_byte_conservation",
     test_high_concurrency_throughput_and_byte_conservation},
};

} // namespace

int main() {
    int passed = 0;
    for (const TestCase& test : kTests) {
        std::cout << "[ RUN      ] " << test.name << '\n';
        test.function();
        ++passed;
        std::cout << "[       OK ] " << test.name << '\n';
    }

    std::cout << "\nRan " << kTests.size() << " tests with " << g_check_count.load()
              << " assertions; failures=" << g_check_failures.load() << '\n';
    return g_check_failures.load() == 0 ? 0 : 1;
}
