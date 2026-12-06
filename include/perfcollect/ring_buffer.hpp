#ifndef PERFCOLLECT_RING_BUFFER_HPP
#define PERFCOLLECT_RING_BUFFER_HPP

#include "perfcollect/perf_event.hpp"

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <map>
#include <stdexcept>
#include <utility>
#include <vector>

namespace perfcollect {

enum class PushResult {
    Published,
    Lost,
    Invalid,
};

enum class PopResult {
    Record,
    Empty,
    Corrupt,
};

struct RingStats {
    std::uint64_t offered = 0;
    std::uint64_t data_published = 0;
    std::uint64_t dropped_events = 0;
    std::uint64_t lost_frames_published = 0;
    std::uint64_t lost_counts_reported = 0;
    std::uint64_t bytes_written = 0;
    std::uint64_t frames_read = 0;
    std::uint64_t frame_bytes_read = 0;
    std::uint64_t data_frames_read = 0;
    std::uint64_t lost_frames_read = 0;
    std::uint64_t corrupt_frames = 0;
    std::uint64_t pending_lost_count = 0;
    std::uint64_t pending_lost_ids = 0;
};

// Single-producer/single-consumer perf_event ring.
//
// The logical head/tail counters are monotonically increasing byte positions.
// Physical storage is indexed with (position & (capacity - 1)). A frame may
// therefore straddle the physical end of the ring and is consumed from two
// contiguous pieces without inserting padding.
//
// Producer:
//   1. validate a complete frame;
//   2. copy all bytes into unpublished storage;
//   3. publish data_head with a release store.
// Consumer:
//   1. acquire-load data_head;
//   2. copy the complete frame, including a possible two-piece wrap;
//   3. advance data_tail with a release store.
class PerfRingBuffer {
public:
    explicit PerfRingBuffer(std::size_t capacity);

    PerfRingBuffer(const PerfRingBuffer&) = delete;
    PerfRingBuffer& operator=(const PerfRingBuffer&) = delete;

    class Producer {
    public:
        explicit Producer(PerfRingBuffer& ring) noexcept : ring_(ring) {}

        PushResult push(const PerfEvent& event);
        std::size_t flush_lost(std::uint64_t timestamp);

        std::uint64_t pending_lost_count() const noexcept;
        std::size_t pending_lost_records() const noexcept;
        std::uint64_t logical_head() const noexcept;
        std::size_t capacity() const noexcept;
        std::uint64_t free_bytes() const noexcept;

    private:
        bool try_publish_frame(const std::vector<std::uint8_t>& frame) noexcept;
        void account_lost(std::uint64_t id, std::uint64_t count);
        void update_hint(std::uint64_t timestamp,
                         std::uint64_t sequence,
                         std::uint32_t cpu) noexcept;
        std::size_t flush_pending_lost();

        PerfRingBuffer& ring_;
        std::vector<std::uint8_t> scratch_;
        std::map<std::uint64_t, std::uint64_t> lost_by_id_;
        std::uint64_t last_timestamp_hint_ = 0;
        std::uint64_t last_sequence_hint_ = 0;
        std::uint32_t last_cpu_hint_ = 0;
        std::uint64_t next_lost_sequence_ = 1ULL << 63U;
    };

    class Consumer {
    public:
        explicit Consumer(PerfRingBuffer& ring) noexcept : ring_(ring) {}

        PopResult pop(PerfEvent& event);
        std::uint64_t available_bytes() const noexcept;
        std::uint64_t logical_tail() const noexcept;
        std::size_t capacity() const noexcept;

    private:
        void copy_out(std::uint64_t position, std::uint8_t* dst, std::size_t bytes) const noexcept;

        PerfRingBuffer& ring_;
        std::vector<std::uint8_t> frame_;
    };

    Producer producer() noexcept { return Producer(*this); }
    Consumer consumer() noexcept { return Consumer(*this); }

    std::size_t capacity() const noexcept { return capacity_; }
    std::uint64_t data_head() const noexcept {
        return head_.load(std::memory_order_acquire);
    }
    std::uint64_t data_tail() const noexcept {
        return tail_.load(std::memory_order_acquire);
    }
    RingStats stats() const noexcept;

private:
    friend class Producer;
    friend class Consumer;

    static bool is_power_of_two(std::size_t value) noexcept {
        return value != 0U && (value & (value - 1U)) == 0U;
    }

    std::vector<std::uint8_t> storage_;
    std::size_t capacity_;
    std::uint64_t mask_;

    alignas(64) std::atomic<std::uint64_t> head_{0};
    alignas(64) std::atomic<std::uint64_t> tail_{0};

    alignas(64) std::atomic<std::uint64_t> offered_{0};
    alignas(64) std::atomic<std::uint64_t> data_published_{0};
    alignas(64) std::atomic<std::uint64_t> dropped_events_{0};
    alignas(64) std::atomic<std::uint64_t> lost_frames_published_{0};
    alignas(64) std::atomic<std::uint64_t> lost_counts_reported_{0};
    alignas(64) std::atomic<std::uint64_t> bytes_written_{0};
    alignas(64) std::atomic<std::uint64_t> frames_read_{0};
    alignas(64) std::atomic<std::uint64_t> frame_bytes_read_{0};
    alignas(64) std::atomic<std::uint64_t> data_frames_read_{0};
    alignas(64) std::atomic<std::uint64_t> lost_frames_read_{0};
    alignas(64) std::atomic<std::uint64_t> corrupt_frames_{0};
    alignas(64) std::atomic<std::uint64_t> pending_lost_count_{0};
    alignas(64) std::atomic<std::uint64_t> pending_lost_ids_{0};
};

inline PerfRingBuffer::PerfRingBuffer(std::size_t capacity)
    : capacity_(capacity),
      mask_(static_cast<std::uint64_t>(capacity) - 1U) {
    if (!is_power_of_two(capacity)) {
        throw std::invalid_argument("PerfRingBuffer capacity must be a power of two");
    }
    if (capacity < 64U) {
        throw std::invalid_argument("PerfRingBuffer capacity must hold a LOST frame");
    }
    storage_.resize(capacity_);
}

inline PushResult PerfRingBuffer::Producer::push(const PerfEvent& event) {
    update_hint(event.timestamp, event.sequence, event.cpu);
    if (!lost_by_id_.empty()) {
        static_cast<void>(flush_pending_lost());
    }
    if (!encode_perf_event(event, scratch_)) {
        return PushResult::Invalid;
    }

    ring_.offered_.fetch_add(1U, std::memory_order_relaxed);
    if (try_publish_frame(scratch_)) {
        ring_.data_published_.fetch_add(1U, std::memory_order_relaxed);
        static_cast<void>(flush_pending_lost());
        return PushResult::Published;
    }

    account_lost(event.id, 1U);
    static_cast<void>(flush_pending_lost());
    return PushResult::Lost;
}

inline std::size_t PerfRingBuffer::Producer::flush_lost(std::uint64_t timestamp) {
    if (timestamp > last_timestamp_hint_) {
        last_timestamp_hint_ = timestamp;
    }
    return flush_pending_lost();
}

inline std::uint64_t PerfRingBuffer::Producer::pending_lost_count() const noexcept {
    return ring_.pending_lost_count_.load(std::memory_order_relaxed);
}

inline std::size_t PerfRingBuffer::Producer::pending_lost_records() const noexcept {
    return lost_by_id_.size();
}

inline std::uint64_t PerfRingBuffer::Producer::logical_head() const noexcept {
    return ring_.head_.load(std::memory_order_relaxed);
}

inline std::size_t PerfRingBuffer::Producer::capacity() const noexcept {
    return ring_.capacity_;
}

inline std::uint64_t PerfRingBuffer::Producer::free_bytes() const noexcept {
    const std::uint64_t tail = ring_.tail_.load(std::memory_order_acquire);
    const std::uint64_t head = ring_.head_.load(std::memory_order_relaxed);
    const std::uint64_t used = head - tail;
    const std::uint64_t capacity = static_cast<std::uint64_t>(ring_.capacity_);
    return used >= capacity ? 0U : capacity - used;
}

inline bool PerfRingBuffer::Producer::try_publish_frame(
    const std::vector<std::uint8_t>& frame) noexcept {
    if (frame.size() < kPerfHeaderBytes || frame.size() > ring_.capacity_) {
        return false;
    }
    PerfEventHeader header{};
    if (!read_perf_header(frame.data(), frame.size(), header) ||
        header.size != frame.size() ||
        (frame.size() & static_cast<std::size_t>(7U)) != 0U) {
        return false;
    }

    const std::uint64_t tail = ring_.tail_.load(std::memory_order_acquire);
    const std::uint64_t head = ring_.head_.load(std::memory_order_relaxed);
    const std::uint64_t capacity = static_cast<std::uint64_t>(ring_.capacity_);
    const std::uint64_t used = head - tail;
    if (used > capacity) {
        return false;
    }
    const std::uint64_t free = capacity - used;
    const std::uint64_t bytes = static_cast<std::uint64_t>(frame.size());
    if (bytes > free) {
        return false;
    }

    const std::uint64_t offset = head & ring_.mask_;
    const std::uint64_t first_available = capacity - offset;
    const std::uint64_t first = std::min(bytes, first_available);
    const std::size_t first_size = static_cast<std::size_t>(first);
    const std::size_t total_size = frame.size();

    std::memcpy(ring_.storage_.data() + static_cast<std::size_t>(offset),
                frame.data(),
                first_size);
    if (first_size < total_size) {
        std::memcpy(ring_.storage_.data(),
                    frame.data() + first_size,
                    total_size - first_size);
    }

    ring_.head_.store(head + bytes, std::memory_order_release);
    ring_.bytes_written_.fetch_add(bytes, std::memory_order_relaxed);
    return true;
}

inline void PerfRingBuffer::Producer::account_lost(std::uint64_t id,
                                                   std::uint64_t count) {
    const std::uint64_t old = lost_by_id_[id];
    lost_by_id_[id] = saturating_add_u64(old, count);
    ring_.dropped_events_.fetch_add(count, std::memory_order_relaxed);
    ring_.pending_lost_count_.fetch_add(count, std::memory_order_relaxed);
    ring_.pending_lost_ids_.store(
        static_cast<std::uint64_t>(lost_by_id_.size()),
        std::memory_order_relaxed);
}

inline void PerfRingBuffer::Producer::update_hint(std::uint64_t timestamp,
                                                  std::uint64_t sequence,
                                                  std::uint32_t cpu) noexcept {
    if (timestamp > last_timestamp_hint_) {
        last_timestamp_hint_ = timestamp;
    }
    if (sequence > last_sequence_hint_) {
        last_sequence_hint_ = sequence;
    }
    last_cpu_hint_ = cpu;
}

inline std::size_t PerfRingBuffer::Producer::flush_pending_lost() {
    std::size_t published = 0;
    while (!lost_by_id_.empty()) {
        auto it = lost_by_id_.begin();
        const std::uint64_t id = it->first;
        const std::uint64_t count = it->second;
        const std::uint64_t timestamp = last_timestamp_hint_;
        const std::uint64_t sequence = next_lost_sequence_;

        PerfEvent lost = PerfEvent::lost(timestamp, sequence, last_cpu_hint_, id, count);
        if (last_sequence_hint_ > sequence) {
            next_lost_sequence_ = saturating_add_u64(last_sequence_hint_, 1U);
        } else {
            next_lost_sequence_ = saturating_add_u64(sequence, 1U);
        }

        if (!encode_perf_event(lost, scratch_) || !try_publish_frame(scratch_)) {
            break;
        }

        lost_by_id_.erase(it);
        ring_.lost_frames_published_.fetch_add(1U, std::memory_order_relaxed);
        ring_.lost_counts_reported_.fetch_add(count, std::memory_order_relaxed);
        ring_.pending_lost_count_.fetch_sub(count, std::memory_order_relaxed);
        ring_.pending_lost_ids_.store(
            static_cast<std::uint64_t>(lost_by_id_.size()),
            std::memory_order_relaxed);
        ++published;
    }
    return published;
}

inline PopResult PerfRingBuffer::Consumer::pop(PerfEvent& event) {
    const std::uint64_t head = ring_.head_.load(std::memory_order_acquire);
    const std::uint64_t tail = ring_.tail_.load(std::memory_order_relaxed);
    if (head == tail) {
        return PopResult::Empty;
    }

    const std::uint64_t available = head - tail;
    if (available < kPerfHeaderBytes || available > static_cast<std::uint64_t>(ring_.capacity_)) {
        ring_.corrupt_frames_.fetch_add(1U, std::memory_order_relaxed);
        return PopResult::Corrupt;
    }

    std::uint8_t header_bytes[kPerfHeaderBytes]{};
    copy_out(tail, header_bytes, kPerfHeaderBytes);
    PerfEventHeader header{};
    if (!read_perf_header(header_bytes, kPerfHeaderBytes, header) ||
        header.size < kPerfHeaderBytes ||
        header.size > ring_.capacity_ ||
        (header.size & static_cast<std::size_t>(7U)) != 0U ||
        static_cast<std::uint64_t>(header.size) > available) {
        ring_.corrupt_frames_.fetch_add(1U, std::memory_order_relaxed);
        return PopResult::Corrupt;
    }

    const std::size_t frame_size = static_cast<std::size_t>(header.size);
    frame_.resize(frame_size);
    copy_out(tail, frame_.data(), frame_size);

    const bool decoded = decode_perf_event(frame_.data(), frame_.size(), event);
    const std::uint64_t next_tail = tail + static_cast<std::uint64_t>(frame_size);
    ring_.tail_.store(next_tail, std::memory_order_release);

    ring_.frames_read_.fetch_add(1U, std::memory_order_relaxed);
    ring_.frame_bytes_read_.fetch_add(static_cast<std::uint64_t>(frame_size),
                                      std::memory_order_relaxed);
    if (header.type == static_cast<std::uint32_t>(PerfRecordType::Lost)) {
        ring_.lost_frames_read_.fetch_add(1U, std::memory_order_relaxed);
    } else {
        ring_.data_frames_read_.fetch_add(1U, std::memory_order_relaxed);
    }

    if (!decoded) {
        ring_.corrupt_frames_.fetch_add(1U, std::memory_order_relaxed);
        return PopResult::Corrupt;
    }
    return PopResult::Record;
}

inline std::uint64_t PerfRingBuffer::Consumer::available_bytes() const noexcept {
    const std::uint64_t head = ring_.head_.load(std::memory_order_acquire);
    const std::uint64_t tail = ring_.tail_.load(std::memory_order_relaxed);
    return head - tail;
}

inline std::uint64_t PerfRingBuffer::Consumer::logical_tail() const noexcept {
    return ring_.tail_.load(std::memory_order_relaxed);
}

inline std::size_t PerfRingBuffer::Consumer::capacity() const noexcept {
    return ring_.capacity_;
}

inline void PerfRingBuffer::Consumer::copy_out(std::uint64_t position,
                                               std::uint8_t* dst,
                                               std::size_t bytes) const noexcept {
    const std::uint64_t offset = position & ring_.mask_;
    const std::uint64_t capacity = static_cast<std::uint64_t>(ring_.capacity_);
    const std::uint64_t first_available = capacity - offset;
    const std::uint64_t first = std::min(static_cast<std::uint64_t>(bytes), first_available);
    const std::size_t first_size = static_cast<std::size_t>(first);

    std::memcpy(dst, ring_.storage_.data() + static_cast<std::size_t>(offset), first_size);
    if (first_size < bytes) {
        std::memcpy(dst + first_size,
                    ring_.storage_.data(),
                    bytes - first_size);
    }
}

inline RingStats PerfRingBuffer::stats() const noexcept {
    RingStats result;
    result.offered = offered_.load(std::memory_order_relaxed);
    result.data_published = data_published_.load(std::memory_order_relaxed);
    result.dropped_events = dropped_events_.load(std::memory_order_relaxed);
    result.lost_frames_published = lost_frames_published_.load(std::memory_order_relaxed);
    result.lost_counts_reported = lost_counts_reported_.load(std::memory_order_relaxed);
    result.bytes_written = bytes_written_.load(std::memory_order_relaxed);
    result.frames_read = frames_read_.load(std::memory_order_relaxed);
    result.frame_bytes_read = frame_bytes_read_.load(std::memory_order_relaxed);
    result.data_frames_read = data_frames_read_.load(std::memory_order_relaxed);
    result.lost_frames_read = lost_frames_read_.load(std::memory_order_relaxed);
    result.corrupt_frames = corrupt_frames_.load(std::memory_order_relaxed);
    result.pending_lost_count = pending_lost_count_.load(std::memory_order_relaxed);
    result.pending_lost_ids = pending_lost_ids_.load(std::memory_order_relaxed);
    return result;
}

} // namespace perfcollect

#endif
