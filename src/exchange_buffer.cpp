#include "gsb/exchange/exchange_buffer.hpp"

#include <algorithm>
#include <limits>
#include <stdexcept>
#include <utility>

namespace gsb::exchange {

namespace {

PullResult MakeError(PullStatus status, std::string message) {
    PullResult result;
    result.status = status;
    result.message = std::move(message);
    return result;
}

std::future<PushStatus> MakeReadyPushFuture(PushStatus status) {
    std::promise<PushStatus> promise;
    promise.set_value(status);
    return promise.get_future();
}

bool FitsBatch(std::size_t used_bytes, std::size_t page_bytes, std::size_t max_bytes) {
    if (used_bytes >= max_bytes) {
        return false;
    }
    return page_bytes <= max_bytes - used_bytes;
}

} // namespace

SerializedPage::SerializedPage() = default;

SerializedPage::SerializedPage(std::uint32_t partition, std::vector<std::uint8_t> payload)
    : partition_(partition),
      payload_(std::make_shared<const std::vector<std::uint8_t>>(std::move(payload))) {}

SerializedPage::SerializedPage(
    std::uint64_t sequence,
    std::uint32_t partition,
    std::shared_ptr<const std::vector<std::uint8_t>> payload)
    : sequence_(sequence), partition_(partition), payload_(std::move(payload)) {}

std::uint64_t SerializedPage::sequence() const noexcept {
    return sequence_;
}

std::uint32_t SerializedPage::partition() const noexcept {
    return partition_;
}

const std::vector<std::uint8_t>& SerializedPage::payload() const noexcept {
    static const std::vector<std::uint8_t> empty_payload;
    if (payload_) {
        return *payload_;
    }
    return empty_payload;
}

std::shared_ptr<const std::vector<std::uint8_t>> SerializedPage::payload_handle() const {
    return payload_;
}

std::size_t SerializedPage::size_bytes() const noexcept {
    return payload_ ? payload_->size() : 0U;
}

bool SerializedPage::has_payload() const noexcept {
    return static_cast<bool>(payload_);
}

ExchangeBuffer::ExchangeBuffer(ExchangeMode mode, BufferConfig config)
    : mode_(mode),
      max_bytes_(config.max_buffered_bytes),
      resume_watermark_bytes_(
          config.resume_watermark_bytes == 0
              ? config.max_buffered_bytes / 2U
              : config.resume_watermark_bytes) {
    if (max_bytes_ == 0U) {
        throw std::invalid_argument("max_buffered_bytes must be greater than zero");
    }
    if (resume_watermark_bytes_ > max_bytes_) {
        throw std::invalid_argument("resume_watermark_bytes must not exceed max_buffered_bytes");
    }
}

ExchangeBuffer::~ExchangeBuffer() {
    std::lock_guard<std::mutex> lock(mutex_);
    FailProducerQueueLocked(PushStatus::Aborted);
    state_ = BufferState::Aborted;
    cv_.notify_all();
}

ExchangeMode ExchangeBuffer::mode() const noexcept {
    return mode_;
}

BufferState ExchangeBuffer::state() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return state_;
}

std::string ExchangeBuffer::abort_reason() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return abort_reason_;
}

BufferStats ExchangeBuffer::stats() const {
    std::lock_guard<std::mutex> lock(mutex_);
    BufferStats result;
    result.state = state_;
    result.buffered_bytes = resident_bytes_;
    result.resume_watermark_bytes = resume_watermark_bytes_;
    result.producer_queue_depth = producer_queue_.size();
    result.consumer_count = consumers_.size();
    result.backpressure_active = backpressure_active_;
    result.total_pages_pushed = total_pages_pushed_;
    result.total_bytes_pushed = total_bytes_pushed_;
    result.total_pages_released = total_pages_released_;
    result.total_bytes_released = total_bytes_released_;
    result.total_pages_discarded = total_pages_discarded_;
    result.total_bytes_discarded = total_bytes_discarded_;
    return result;
}

std::vector<PageSnapshot> ExchangeBuffer::snapshot_pages() const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<PageSnapshot> snapshots;
    snapshots.reserve(pages_.size());
    for (const auto& entry : pages_) {
        const PagePtr& page = entry.second;
        PageSnapshot snapshot;
        snapshot.sequence = page->sequence;
        snapshot.partition = page->partition;
        snapshot.bytes = page->bytes;
        snapshot.ref_count = page->ref_count;
        snapshot.claimed = page->claimed;
        snapshot.owner = page->owner;
        snapshots.push_back(std::move(snapshot));
    }
    return snapshots;
}

bool ExchangeBuffer::AddConsumer(
    const std::string& consumer_id,
    std::uint32_t partition,
    std::uint64_t start_token) {
    if (consumer_id.empty()) {
        return false;
    }

    std::lock_guard<std::mutex> lock(mutex_);
    if (state_ != BufferState::Open) {
        return false;
    }
    if (consumers_.find(consumer_id) != consumers_.end()) {
        return false;
    }
    if (mode_ == ExchangeMode::Partitioned) {
        for (const auto& entry : consumers_) {
            if (entry.second->partition == partition) {
                return false;
            }
        }
    }

    ConsumerPtr consumer = std::make_unique<Consumer>();
    consumer->id = consumer_id;
    consumer->mode = mode_;
    consumer->partition = partition;
    consumer->ack_token = start_token;
    consumer->delivered_token = start_token;

    if (mode_ == ExchangeMode::Broadcast) {
        for (const auto& entry : pages_) {
            if (entry.first > start_token) {
                ++entry.second->ref_count;
            }
        }
    }

    consumers_.emplace(consumer_id, std::move(consumer));
    cv_.notify_all();
    return true;
}

bool ExchangeBuffer::RemoveConsumer(const std::string& consumer_id) {
    bool removed = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        ConsumerMap::iterator found = consumers_.find(consumer_id);
        if (found == consumers_.end()) {
            return false;
        }

        Consumer& consumer = *found->second;
        ReleaseAllForConsumerLocked(consumer);
        consumers_.erase(found);
        removed = true;
        AfterReleaseLocked();
    }
    DispatchBackpressureEvents();
    return removed;
}

bool ExchangeBuffer::HasConsumer(const std::string& consumer_id) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return consumers_.find(consumer_id) != consumers_.end();
}

PushStatus ExchangeBuffer::Push(std::uint32_t partition, std::vector<std::uint8_t> page) {
    std::future<PushStatus> future = PushAsync(partition, std::move(page));
    const PushStatus status = future.get();
    DispatchBackpressureEvents();
    return status;
}

PushStatus ExchangeBuffer::Push(const SerializedPage& page) {
    std::future<PushStatus> future = PushAsync(page);
    const PushStatus status = future.get();
    DispatchBackpressureEvents();
    return status;
}

std::future<PushStatus> ExchangeBuffer::PushAsync(
    std::uint32_t partition,
    std::vector<std::uint8_t> page) {
    auto payload = std::make_shared<const std::vector<std::uint8_t>>(std::move(page));
    return EnqueuePush(partition, std::move(payload));
}

std::future<PushStatus> ExchangeBuffer::PushAsync(const SerializedPage& page) {
    std::shared_ptr<const std::vector<std::uint8_t>> payload = page.payload_handle();
    if (!payload) {
        payload = std::make_shared<const std::vector<std::uint8_t>>();
    }
    return EnqueuePush(page.partition(), std::move(payload));
}

std::future<PushStatus> ExchangeBuffer::EnqueuePush(
    std::uint32_t partition,
    std::shared_ptr<const std::vector<std::uint8_t>> payload) {
    const std::size_t page_bytes = payload ? payload->size() : 0U;
    if (page_bytes > max_bytes_) {
        return MakeReadyPushFuture(PushStatus::PageTooLarge);
    }

    std::future<PushStatus> completion;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (state_ == BufferState::Aborted) {
            return MakeReadyPushFuture(PushStatus::Aborted);
        }
        if (state_ == BufferState::Flushing || state_ == BufferState::Finished) {
            return MakeReadyPushFuture(PushStatus::InvalidState);
        }

        ProducerRequest request;
        request.partition = partition;
        request.payload = std::move(payload);
        request.bytes = page_bytes;
        completion = request.completion.get_future();
        producer_queue_.push_back(std::move(request));
        DrainProducerQueueLocked();
    }
    DispatchBackpressureEvents();
    return completion;
}

PullResult ExchangeBuffer::Get(
    const std::string& consumer_id,
    std::uint64_t token,
    std::size_t max_bytes) {
    return GetFor(consumer_id, token, max_bytes, std::chrono::milliseconds{-1});
}

PullResult ExchangeBuffer::TryGet(
    const std::string& consumer_id,
    std::uint64_t token,
    std::size_t max_bytes) {
    return GetFor(consumer_id, token, max_bytes, std::chrono::milliseconds{0});
}

PullResult ExchangeBuffer::GetFor(
    const std::string& consumer_id,
    std::uint64_t token,
    std::size_t max_bytes,
    std::chrono::milliseconds timeout) {
    if (max_bytes == 0U) {
        return MakeError(PullStatus::InvalidArgument, "max_bytes must be greater than zero");
    }

    PullResult result = MakeError(PullStatus::NoData, "timed out waiting for a page batch");
    std::unique_lock<std::mutex> lock(mutex_);
    const bool infinite_wait = timeout.count() < 0;
    const std::chrono::steady_clock::time_point deadline =
        std::chrono::steady_clock::now() + timeout;

    while (true) {
        result = GetOnceLocked(consumer_id, token, max_bytes);
        if (result.status != PullStatus::NoData) {
            break;
        }
        if (timeout.count() == 0) {
            break;
        }
        if (infinite_wait) {
            cv_.wait(lock);
        } else if (cv_.wait_until(lock, deadline) == std::cv_status::timeout) {
            break;
        }
    }

    lock.unlock();
    DispatchBackpressureEvents();
    return result;
}

PullResult ExchangeBuffer::GetOnceLocked(
    const std::string& consumer_id,
    std::uint64_t token,
    std::size_t max_bytes) {
    ConsumerMap::iterator consumer_found = consumers_.find(consumer_id);
    if (consumer_found == consumers_.end()) {
        return MakeError(PullStatus::UnknownConsumer, "consumer is not registered");
    }
    Consumer& consumer = *consumer_found->second;

    if (state_ == BufferState::Aborted) {
        return MakeError(PullStatus::Aborted, abort_reason_);
    }
    if (state_ == BufferState::Finished) {
        return TerminalResult(consumer, PullStatus::EndOfStream);
    }

    // An identical request token after a completed response is a network
    // retry. Re-send the still-unacknowledged members of that batch.
    if (consumer.last_response_token != 0 && token == consumer.last_request_token) {
        std::vector<PagePtr> replay_batch = SelectReplayLocked(consumer, max_bytes);
        if (!replay_batch.empty()) {
            ++consumer.get_count;
            return BuildBatchResult(
                consumer, replay_batch, true, consumer.last_response_token);
        }
        PullResult duplicate;
        duplicate.status = PullStatus::Ok;
        duplicate.token = consumer.last_response_token;
        duplicate.replayed = true;
        duplicate.message = "replayed batch has no unacknowledged pages";
        return duplicate;
    }

    if (token < consumer.ack_token) {
        return MakeError(PullStatus::InvalidToken, "token is behind the acknowledged cursor");
    }
    if (token > consumer.delivered_token) {
        return MakeError(PullStatus::InvalidToken, "token is ahead of the delivered cursor");
    }

    if (token > consumer.ack_token) {
        AdvanceAckLocked(consumer, token);
        AfterReleaseLocked();
    }

    std::vector<PagePtr> batch = SelectNormalLocked(consumer, token, max_bytes);
    if (!batch.empty()) {
        consumer.last_request_token = token;
        consumer.last_response_token = batch.back()->sequence;
        consumer.last_batch_sequences.clear();
        for (const PagePtr& page : batch) {
            consumer.last_batch_sequences.push_back(page->sequence);
        }
        consumer.delivered_token = std::max(consumer.delivered_token, consumer.last_response_token);
        consumer.get_count += 1;
        for (const PagePtr& page : batch) {
            consumer.delivered_bytes += static_cast<std::uint64_t>(page->bytes);
        }
        return BuildBatchResult(
            consumer, batch, false, consumer.last_response_token);
    }

    if (state_ == BufferState::Flushing || state_ == BufferState::Finished) {
        return TerminalResult(consumer, PullStatus::EndOfStream);
    }
    return MakeError(PullStatus::NoData, "no page batch is currently available");
}

PullResult ExchangeBuffer::BuildBatchResult(
    const Consumer& consumer,
    const std::vector<PagePtr>& batch,
    bool replayed,
    std::uint64_t response_token) const {
    PullResult result;
    result.status = PullStatus::Ok;
    result.token = response_token;
    result.replayed = replayed;
    result.pages.reserve(batch.size());

    std::size_t total_bytes = 0;
    for (const PagePtr& page : batch) {
        result.pages.emplace_back(page->sequence, page->partition, page->payload);
        total_bytes += page->bytes;
    }
    result.bytes = total_bytes;
    (void)consumer;
    return result;
}

PullResult ExchangeBuffer::TerminalResult(
    const Consumer& consumer,
    PullStatus status) const {
    PullResult result;
    result.status = status;
    result.token = consumer.ack_token;
    result.end_of_stream = status == PullStatus::EndOfStream;
    result.message = status == PullStatus::EndOfStream
        ? "all pages for this consumer have been drained"
        : "buffer is terminated";
    return result;
}

std::vector<ExchangeBuffer::PagePtr> ExchangeBuffer::SelectNormalLocked(
    Consumer& consumer,
    std::uint64_t token,
    std::size_t max_bytes) {
    std::vector<PagePtr> batch;
    std::size_t used_bytes = 0;

    for (PageMap::iterator it = pages_.upper_bound(token); it != pages_.end(); ++it) {
        Page& page = *it->second;
        bool eligible = false;
        if (consumer.mode == ExchangeMode::Broadcast) {
            eligible = true;
        } else if (consumer.mode == ExchangeMode::Partitioned) {
            eligible = page.partition == consumer.partition;
        } else {
            eligible = !page.claimed;
        }

        if (!eligible) {
            continue;
        }
        if (!batch.empty() && !FitsBatch(used_bytes, page.bytes, max_bytes)) {
            break;
        }

        batch.push_back(it->second);
        used_bytes += page.bytes;
        if (consumer.mode == ExchangeMode::Arbitrary) {
            page.claimed = true;
            page.owner = consumer.id;
        }
    }
    return batch;
}

std::vector<ExchangeBuffer::PagePtr> ExchangeBuffer::SelectReplayLocked(
    const Consumer& consumer,
    std::size_t max_bytes) const {
    std::vector<PagePtr> batch;
    std::size_t used_bytes = 0;

    for (std::uint64_t sequence : consumer.last_batch_sequences) {
        PageMap::const_iterator found = pages_.find(sequence);
        if (found == pages_.end()) {
            continue;
        }
        const Page& page = *found->second;
        if (page.sequence <= consumer.ack_token) {
            continue;
        }

        bool still_owned = false;
        if (consumer.mode == ExchangeMode::Broadcast) {
            still_owned = true;
        } else if (consumer.mode == ExchangeMode::Partitioned) {
            still_owned = page.partition == consumer.partition;
        } else {
            still_owned = page.claimed && page.owner == consumer.id;
        }
        if (!still_owned) {
            continue;
        }
        if (!batch.empty() && !FitsBatch(used_bytes, page.bytes, max_bytes)) {
            break;
        }

        batch.push_back(found->second);
        used_bytes += page.bytes;
    }
    return batch;
}

PullStatus ExchangeBuffer::Ack(const std::string& consumer_id, std::uint64_t token) {
    PullStatus status = PullStatus::Ok;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        ConsumerMap::iterator found = consumers_.find(consumer_id);
        if (found == consumers_.end()) {
            return PullStatus::UnknownConsumer;
        }
        if (state_ == BufferState::Aborted) {
            return PullStatus::Aborted;
        }

        Consumer& consumer = *found->second;
        if (token > consumer.delivered_token) {
            return PullStatus::InvalidToken;
        }
        if (token > consumer.ack_token) {
            AdvanceAckLocked(consumer, token);
            AfterReleaseLocked();
        }
    }
    DispatchBackpressureEvents();
    return status;
}

LifecycleStatus ExchangeBuffer::MarkNoMoreBuffers() {
    LifecycleStatus status = LifecycleStatus::Ok;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (state_ == BufferState::Aborted) {
            return LifecycleStatus::Aborted;
        }
        if (state_ == BufferState::NoMoreBuffers) {
            return LifecycleStatus::Ok;
        }
        if (state_ != BufferState::Open) {
            return LifecycleStatus::InvalidState;
        }
        state_ = BufferState::NoMoreBuffers;
        cv_.notify_all();
    }
    DispatchBackpressureEvents();
    return status;
}

LifecycleStatus ExchangeBuffer::Finish() {
    LifecycleStatus status = LifecycleStatus::Ok;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (state_ == BufferState::Aborted) {
            return LifecycleStatus::Aborted;
        }
        if (state_ == BufferState::Finished) {
            return LifecycleStatus::Ok;
        }
        if (state_ != BufferState::NoMoreBuffers) {
            return LifecycleStatus::InvalidState;
        }
        if (!producer_queue_.empty()) {
            return LifecycleStatus::InvalidState;
        }

        state_ = BufferState::Flushing;
        cv_.notify_all();
        DiscardZeroReferencePagesLocked();
        MaybeFinishLocked();
    }
    DispatchBackpressureEvents();
    return status;
}

bool ExchangeBuffer::WaitForFinished(std::chrono::milliseconds timeout) {
    std::unique_lock<std::mutex> lock(mutex_);
    if (state_ == BufferState::Finished || state_ == BufferState::Aborted) {
        return state_ == BufferState::Finished;
    }
    if (timeout.count() < 0) {
        cv_.wait(lock, [this] {
            return state_ == BufferState::Finished || state_ == BufferState::Aborted;
        });
    } else {
        cv_.wait_for(lock, timeout, [this] {
            return state_ == BufferState::Finished || state_ == BufferState::Aborted;
        });
    }
    return state_ == BufferState::Finished;
}

void ExchangeBuffer::Abort(std::string reason) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        AbortLocked(std::move(reason));
    }
    DispatchBackpressureEvents();
}

void ExchangeBuffer::SetBackpressureCallback(BackpressureCallback callback) {
    std::lock_guard<std::mutex> lock(event_mutex_);
    backpressure_callback_ = std::move(callback);
}

std::vector<BackpressureEvent> ExchangeBuffer::PollBackpressureEvents() {
    std::lock_guard<std::mutex> lock(event_mutex_);
    std::vector<BackpressureEvent> events;
    events.reserve(event_queue_.size());
    while (!event_queue_.empty()) {
        events.push_back(event_queue_.front());
        event_queue_.pop_front();
    }
    if (!events.empty()) {
        last_dispatched_event_sequence_ = events.back().sequence;
    }
    return events;
}

bool ExchangeBuffer::WaitForBackpressureEvent(
    std::chrono::milliseconds timeout,
    BackpressureEvent& event) {
    std::unique_lock<std::mutex> lock(event_mutex_);
    if (event_queue_.empty()) {
        if (timeout.count() < 0) {
            event_cv_.wait(lock);
        } else {
            event_cv_.wait_for(lock, timeout, [this] {
                return !event_queue_.empty();
            });
        }
    }
    if (event_queue_.empty()) {
        return false;
    }
    event = event_queue_.front();
    event_queue_.pop_front();
    last_dispatched_event_sequence_ = std::max(
        last_dispatched_event_sequence_, event.sequence);
    return true;
}

void ExchangeBuffer::DispatchBackpressureEvents() {
    std::vector<BackpressureEvent> events;
    BackpressureCallback callback;
    {
        std::lock_guard<std::mutex> lock(event_mutex_);
        callback = backpressure_callback_;
        if (!callback) {
            return;
        }
        for (const BackpressureEvent& queued : event_queue_) {
            if (queued.sequence > last_dispatched_event_sequence_) {
                events.push_back(queued);
            }
        }
        if (!events.empty()) {
            last_dispatched_event_sequence_ = events.back().sequence;
        }
    }
    if (callback) {
        for (const BackpressureEvent& event : events) {
            callback(event);
        }
    }
}

std::uint64_t ExchangeBuffer::InitialReferenceCountLocked() const {
    if (mode_ == ExchangeMode::Broadcast) {
        return static_cast<std::uint64_t>(consumers_.size());
    }
    return 1U;
}

void ExchangeBuffer::AdmitRequestLocked(ProducerRequest& request) {
    PagePtr page = std::make_shared<Page>();
    page->sequence = ++next_sequence_;
    page->partition = request.partition;
    page->payload = request.payload;
    page->bytes = request.bytes;
    page->ref_count = InitialReferenceCountLocked();

    pages_.emplace(page->sequence, page);
    resident_bytes_ += page->bytes;
    total_pages_pushed_ += 1U;
    total_bytes_pushed_ += static_cast<std::uint64_t>(page->bytes);
    cv_.notify_all();
}

void ExchangeBuffer::DrainProducerQueueLocked() {
    if (backpressure_active_) {
        return;
    }

    while (!producer_queue_.empty()) {
        ProducerRequest& request = producer_queue_.front();
        if (state_ != BufferState::Open && state_ != BufferState::NoMoreBuffers) {
            FailProducerQueueLocked(PushStatus::InvalidState);
            return;
        }

        if (request.bytes > max_bytes_) {
            request.completion.set_value(PushStatus::PageTooLarge);
            producer_queue_.pop_front();
            continue;
        }

        if (resident_bytes_ > max_bytes_ - request.bytes) {
            if (!backpressure_active_) {
                backpressure_active_ = true;
                EmitBackpressureEventLocked(BackpressureEventType::Blocked);
            }
            break;
        }

        AdmitRequestLocked(request);
        request.completion.set_value(PushStatus::Ok);
        producer_queue_.pop_front();
    }
}

void ExchangeBuffer::FailProducerQueueLocked(PushStatus status) {
    while (!producer_queue_.empty()) {
        ProducerRequest& request = producer_queue_.front();
        request.completion.set_value(status);
        producer_queue_.pop_front();
    }
    backpressure_active_ = false;
}

void ExchangeBuffer::AdvanceAckLocked(Consumer& consumer, std::uint64_t token) {
    if (token <= consumer.ack_token) {
        return;
    }
    const std::uint64_t previous_token = consumer.ack_token;
    consumer.ack_token = token;
    consumer.ack_count += 1U;
    ReleaseRangeLocked(consumer, previous_token, token);
}

void ExchangeBuffer::ReleaseRangeLocked(
    Consumer& consumer,
    std::uint64_t begin_exclusive,
    std::uint64_t end_inclusive) {
    for (PageMap::iterator it = pages_.begin(); it != pages_.end();) {
        Page& page = *it->second;
        if (page.sequence <= begin_exclusive || page.sequence > end_inclusive) {
            ++it;
            continue;
        }

        bool belongs_to_consumer = false;
        if (consumer.mode == ExchangeMode::Broadcast) {
            belongs_to_consumer = true;
        } else if (consumer.mode == ExchangeMode::Partitioned) {
            belongs_to_consumer = page.partition == consumer.partition;
        } else {
            belongs_to_consumer = page.claimed && page.owner == consumer.id;
        }

        if (!belongs_to_consumer) {
            ++it;
            continue;
        }

        if (page.ref_count > 0U) {
            --page.ref_count;
        }
        if (page.ref_count == 0U) {
            resident_bytes_ -= page.bytes;
            total_pages_released_ += 1U;
            total_bytes_released_ += static_cast<std::uint64_t>(page.bytes);
            it = pages_.erase(it);
        } else {
            ++it;
        }
    }
}

void ExchangeBuffer::ReleaseAllForConsumerLocked(Consumer& consumer) {
    if (consumer.mode == ExchangeMode::Arbitrary) {
        for (PageMap::iterator it = pages_.begin(); it != pages_.end();) {
            Page& page = *it->second;
            if (page.claimed && page.owner == consumer.id) {
                page.ref_count = 0;
                resident_bytes_ -= page.bytes;
                total_pages_released_ += 1U;
                total_bytes_released_ += static_cast<std::uint64_t>(page.bytes);
                it = pages_.erase(it);
            } else {
                ++it;
            }
        }
        return;
    }

    ReleaseRangeLocked(
        consumer,
        consumer.ack_token,
        std::numeric_limits<std::uint64_t>::max());
}

void ExchangeBuffer::AfterReleaseLocked() {
    if (backpressure_active_ && resident_bytes_ <= resume_watermark_bytes_) {
        backpressure_active_ = false;
        EmitBackpressureEventLocked(BackpressureEventType::Resumed);
        DrainProducerQueueLocked();
    } else if (!backpressure_active_) {
        DrainProducerQueueLocked();
    }
    MaybeFinishLocked();
    cv_.notify_all();
}

void ExchangeBuffer::DiscardZeroReferencePagesLocked() {
    for (PageMap::iterator it = pages_.begin(); it != pages_.end();) {
        Page& page = *it->second;
        if (page.ref_count != 0U) {
            ++it;
            continue;
        }
        total_pages_discarded_ += 1U;
        total_bytes_discarded_ += static_cast<std::uint64_t>(page.bytes);
        resident_bytes_ -= page.bytes;
        it = pages_.erase(it);
    }
}

void ExchangeBuffer::MaybeFinishLocked() {
    if (state_ != BufferState::Flushing || !pages_.empty()) {
        return;
    }
    state_ = BufferState::Finished;
    cv_.notify_all();
}

void ExchangeBuffer::AbortLocked(std::string reason) {
    if (state_ == BufferState::Aborted) {
        return;
    }
    state_ = BufferState::Aborted;
    abort_reason_ = std::move(reason);
    FailProducerQueueLocked(PushStatus::Aborted);

    std::uint64_t discarded_pages = 0;
    std::uint64_t discarded_bytes = 0;
    for (const auto& entry : pages_) {
        ++discarded_pages;
        discarded_bytes += static_cast<std::uint64_t>(entry.second->bytes);
    }
    total_pages_discarded_ += discarded_pages;
    total_bytes_discarded_ += discarded_bytes;
    resident_bytes_ = 0;
    pages_.clear();
    cv_.notify_all();
}

void ExchangeBuffer::EmitBackpressureEventLocked(BackpressureEventType type) {
    BackpressureEvent event;
    event.type = type;
    event.sequence = ++next_event_sequence_;
    event.buffered_bytes = resident_bytes_;
    event.limit_bytes = max_bytes_;
    event.resume_watermark_bytes = resume_watermark_bytes_;
    event.pending_producers = producer_queue_.size();
    event.at = std::chrono::steady_clock::now();

    {
        std::lock_guard<std::mutex> event_lock(event_mutex_);
        event_queue_.push_back(event);
        event_cv_.notify_all();
    }
}

} // namespace gsb::exchange
