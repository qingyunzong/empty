#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <condition_variable>
#include <deque>
#include <functional>
#include <future>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace gsb::exchange {

enum class ExchangeMode : std::uint8_t {
    Partitioned,
    Broadcast,
    Arbitrary,
};

enum class BufferState : std::uint8_t {
    Open,
    NoMoreBuffers,
    Flushing,
    Finished,
    Aborted,
};

enum class PushStatus : std::uint8_t {
    Ok,
    InvalidArgument,
    PageTooLarge,
    InvalidState,
    Aborted,
};

enum class PullStatus : std::uint8_t {
    Ok,
    NoData,
    EndOfStream,
    InvalidToken,
    UnknownConsumer,
    InvalidArgument,
    InvalidState,
    Aborted,
};

enum class LifecycleStatus : std::uint8_t {
    Ok,
    InvalidState,
    Aborted,
};

enum class BackpressureEventType : std::uint8_t {
    Blocked,
    Resumed,
};

class SerializedPage {
public:
    SerializedPage();
    SerializedPage(std::uint32_t partition, std::vector<std::uint8_t> payload);
    SerializedPage(
        std::uint64_t sequence,
        std::uint32_t partition,
        std::shared_ptr<const std::vector<std::uint8_t>> payload);

    std::uint64_t sequence() const noexcept;
    std::uint32_t partition() const noexcept;
    const std::vector<std::uint8_t>& payload() const noexcept;
    std::shared_ptr<const std::vector<std::uint8_t>> payload_handle() const;
    std::size_t size_bytes() const noexcept;
    bool has_payload() const noexcept;

private:
    std::uint64_t sequence_ = 0;
    std::uint32_t partition_ = 0;
    std::shared_ptr<const std::vector<std::uint8_t>> payload_;
};

struct BufferConfig {
    std::size_t max_buffered_bytes = static_cast<std::size_t>(64) * 1024 * 1024;

    // Zero selects max_buffered_bytes / 2. Recovery is signaled at or below
    // this low-water mark after a high-water/limit stall.
    std::size_t resume_watermark_bytes = 0;
};

struct BackpressureEvent {
    BackpressureEventType type = BackpressureEventType::Blocked;
    std::uint64_t sequence = 0;
    std::size_t buffered_bytes = 0;
    std::size_t limit_bytes = 0;
    std::size_t resume_watermark_bytes = 0;
    std::size_t pending_producers = 0;
    std::chrono::steady_clock::time_point at;
};

using BackpressureCallback = std::function<void(const BackpressureEvent&)>;

struct BufferStats {
    BufferState state = BufferState::Open;
    std::size_t buffered_bytes = 0;
    std::size_t resume_watermark_bytes = 0;
    std::size_t producer_queue_depth = 0;
    std::size_t consumer_count = 0;
    bool backpressure_active = false;

    std::uint64_t total_pages_pushed = 0;
    std::uint64_t total_bytes_pushed = 0;
    std::uint64_t total_pages_released = 0;
    std::uint64_t total_bytes_released = 0;
    std::uint64_t total_pages_discarded = 0;
    std::uint64_t total_bytes_discarded = 0;
};

struct PageSnapshot {
    std::uint64_t sequence = 0;
    std::uint32_t partition = 0;
    std::size_t bytes = 0;
    std::uint64_t ref_count = 0;
    bool claimed = false;
    std::string owner;
};

struct PullResult {
    PullStatus status = PullStatus::Ok;

    // Boundary token to pass to the next Get/Ack call.
    std::uint64_t token = 0;
    std::vector<SerializedPage> pages;
    std::size_t bytes = 0;
    bool replayed = false;
    bool end_of_stream = false;
    std::string message;
};

class ExchangeBuffer {
public:
    explicit ExchangeBuffer(ExchangeMode mode, BufferConfig config = {});
    ~ExchangeBuffer();

    ExchangeBuffer(const ExchangeBuffer&) = delete;
    ExchangeBuffer& operator=(const ExchangeBuffer&) = delete;

    ExchangeMode mode() const noexcept;
    BufferState state() const;
    std::string abort_reason() const;
    BufferStats stats() const;
    std::vector<PageSnapshot> snapshot_pages() const;

    bool AddConsumer(
        const std::string& consumer_id,
        std::uint32_t partition = 0,
        std::uint64_t start_token = 0);
    bool RemoveConsumer(const std::string& consumer_id);
    bool HasConsumer(const std::string& consumer_id) const;

    PushStatus Push(std::uint32_t partition, std::vector<std::uint8_t> page);
    PushStatus Push(const SerializedPage& page);

    std::future<PushStatus> PushAsync(
        std::uint32_t partition,
        std::vector<std::uint8_t> page);
    std::future<PushStatus> PushAsync(const SerializedPage& page);

    // Blocks until a non-empty batch, terminal state, protocol error, or
    // timeout. A negative timeout means wait indefinitely.
    PullResult Get(
        const std::string& consumer_id,
        std::uint64_t token,
        std::size_t max_bytes);
    PullResult GetFor(
        const std::string& consumer_id,
        std::uint64_t token,
        std::size_t max_bytes,
        std::chrono::milliseconds timeout);
    PullResult TryGet(
        const std::string& consumer_id,
        std::uint64_t token,
        std::size_t max_bytes);

    // Acknowledges every contiguous page boundary through token. It is
    // idempotent for tokens at or below the consumer's acknowledged cursor.
    PullStatus Ack(const std::string& consumer_id, std::uint64_t token);

    LifecycleStatus MarkNoMoreBuffers();
    LifecycleStatus Finish();
    bool WaitForFinished(std::chrono::milliseconds timeout);
    void Abort(std::string reason = {});

    void SetBackpressureCallback(BackpressureCallback callback);
    std::vector<BackpressureEvent> PollBackpressureEvents();
    bool WaitForBackpressureEvent(
        std::chrono::milliseconds timeout,
        BackpressureEvent& event);
    void DispatchBackpressureEvents();

private:
    struct Page {
        std::uint64_t sequence = 0;
        std::uint32_t partition = 0;
        std::shared_ptr<const std::vector<std::uint8_t>> payload;
        std::size_t bytes = 0;
        std::uint64_t ref_count = 0;
        bool claimed = false;
        std::string owner;
    };

    struct Consumer {
        std::string id;
        ExchangeMode mode = ExchangeMode::Arbitrary;
        std::uint32_t partition = 0;
        std::uint64_t ack_token = 0;
        std::uint64_t delivered_token = 0;
        std::uint64_t last_request_token = 0;
        std::uint64_t last_response_token = 0;
        std::deque<std::uint64_t> last_batch_sequences;
        std::uint64_t get_count = 0;
        std::uint64_t ack_count = 0;
        std::uint64_t delivered_bytes = 0;
    };

    struct ProducerRequest {
        std::uint32_t partition = 0;
        std::shared_ptr<const std::vector<std::uint8_t>> payload;
        std::size_t bytes = 0;
        std::promise<PushStatus> completion;
    };

    using PagePtr = std::shared_ptr<Page>;
    using ConsumerPtr = std::unique_ptr<Consumer>;
    using PageMap = std::map<std::uint64_t, PagePtr>;
    using ConsumerMap = std::map<std::string, ConsumerPtr>;

    std::future<PushStatus> EnqueuePush(
        std::uint32_t partition,
        std::shared_ptr<const std::vector<std::uint8_t>> payload);

    PullResult GetOnceLocked(
        const std::string& consumer_id,
        std::uint64_t token,
        std::size_t max_bytes);
    PullResult BuildBatchResult(
        const Consumer& consumer,
        const std::vector<PagePtr>& batch,
        bool replayed,
        std::uint64_t response_token) const;
    PullResult TerminalResult(const Consumer& consumer, PullStatus status) const;
    std::vector<PagePtr> SelectNormalLocked(
        Consumer& consumer,
        std::uint64_t token,
        std::size_t max_bytes);
    std::vector<PagePtr> SelectReplayLocked(
        const Consumer& consumer,
        std::size_t max_bytes) const;

    std::uint64_t InitialReferenceCountLocked() const;
    void AdmitRequestLocked(ProducerRequest& request);
    void DrainProducerQueueLocked();
    void FailProducerQueueLocked(PushStatus status);
    void AdvanceAckLocked(Consumer& consumer, std::uint64_t token);
    void ReleaseRangeLocked(
        Consumer& consumer,
        std::uint64_t begin_exclusive,
        std::uint64_t end_inclusive);
    void ReleaseAllForConsumerLocked(Consumer& consumer);
    void AfterReleaseLocked();
    void DiscardZeroReferencePagesLocked();
    void MaybeFinishLocked();
    void AbortLocked(std::string reason);

    void EmitBackpressureEventLocked(BackpressureEventType type);

    mutable std::mutex mutex_;
    std::condition_variable cv_;

    ExchangeMode mode_;
    std::size_t max_bytes_;
    std::size_t resume_watermark_bytes_;
    BufferState state_ = BufferState::Open;
    std::string abort_reason_;

    std::uint64_t next_sequence_ = 0;
    std::size_t resident_bytes_ = 0;
    std::uint64_t total_pages_pushed_ = 0;
    std::uint64_t total_bytes_pushed_ = 0;
    std::uint64_t total_pages_released_ = 0;
    std::uint64_t total_bytes_released_ = 0;
    std::uint64_t total_pages_discarded_ = 0;
    std::uint64_t total_bytes_discarded_ = 0;

    bool backpressure_active_ = false;
    PageMap pages_;
    ConsumerMap consumers_;
    std::deque<ProducerRequest> producer_queue_;

    std::mutex event_mutex_;
    std::condition_variable event_cv_;
    std::deque<BackpressureEvent> event_queue_;
    BackpressureCallback backpressure_callback_;
    std::uint64_t next_event_sequence_ = 0;
    std::uint64_t last_dispatched_event_sequence_ = 0;
};

} // namespace gsb::exchange
