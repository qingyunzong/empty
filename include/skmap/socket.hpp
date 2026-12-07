// SPDX-License-Identifier: MIT
//
// Virtual socket handle, bounded FIFO send/receive queues with backpressure
// pending state and the per-stream apply/cork gate.
#pragma once

#include "skmap/policy.hpp"
#include "skmap/scatterlist.hpp"
#include "skmap/types.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <vector>

namespace skmap {

// A redirect message that could not fit the target queue and is waiting for
// consumption to free watermark space.
struct PendingDelivery {
    SkMsg message;
    std::uint64_t sequence = 0;
    std::uint64_t origin_id = 0;
};

// Bounded byte queue holding whole `SkMsg` FIFO items plus a FIFO of pending
// deliveries. Once a message is pending, later submissions queue behind it so
// per-destination ordering is never violated.
class BoundedByteQueue {
public:
    enum class SubmitResult { Accepted, Pending };

    explicit BoundedByteQueue(std::size_t capacity_bytes);

    std::size_t capacity() const noexcept { return capacity_bytes_; }
    std::size_t bytes() const noexcept { return queued_bytes_; }
    std::size_t message_count() const noexcept { return items_.size(); }
    std::size_t pending_count() const noexcept { return pending_.size(); }
    std::size_t pending_bytes() const noexcept;
    bool has_pending() const noexcept { return !pending_.empty(); }

    // Enqueue atomically if space allows; otherwise append to the pending
    // FIFO (behind any existing pending message).
    SubmitResult submit(SkMsg message, std::uint64_t sequence, std::uint64_t origin_id);

    // Move as many head pending messages as fit into the active queue.
    // Returns the number resumed. Head-of-line blocking preserves FIFO order.
    std::size_t pump_pending();

    // Copy up to `output.size()` bytes from the front and trim consumed bytes
    // from the front scatterlist (exercising `SkMsg::pop_data`).
    std::size_t read(MutableByteView output);

    // Consume `count` bytes without copying (tx drain / wire flush).
    std::size_t discard(std::size_t count);

    std::vector<Byte> drain_all();

    // Drop every pending delivery and return the number cancelled.
    std::size_t clear_pending();
    void clear_items();
    std::size_t clear_all();

private:
    bool fits(std::size_t length) const noexcept {
        return queued_bytes_ + length <= capacity_bytes_;
    }
    void push_item(SkMsg message);

    std::size_t capacity_bytes_;
    std::size_t queued_bytes_ = 0;
    std::deque<SkMsg> items_;
    std::deque<PendingDelivery> pending_;
};

// Per-connection stream gate implementing `msg_apply_bytes` exemption and
// `msg_cork_bytes` half-packet accumulation across multiple `send` calls.
struct StreamGate {
    // Remaining exempt byte budget that reuses `cached_verdict` without
    // invoking the policy.
    std::uint64_t apply_remaining = 0;
    bool has_cached_verdict = false;
    Verdict cached_verdict = Verdict::pass();

    // Active cork episode.
    bool cork_active = false;
    std::uint64_t cork_target = 0;
    std::vector<Byte> cork_buffer;
};

// A virtual established connection endpoint. Instances are owned by the engine
// registry and by map entries through `shared_ptr`, so map removal and close
// never leave dangling handles.
class SkSocket {
public:
    SkSocket(std::uint64_t id, Tuple4 tuple, SocketConfig config);

    std::uint64_t id() const noexcept { return id_; }
    const Tuple4& tuple() const noexcept { return tuple_; }
    const SocketConfig& config() const noexcept { return config_; }

    SocketState state() const noexcept { return state_.load(std::memory_order_acquire); }
    void set_state(SocketState state) noexcept {
        state_.store(state, std::memory_order_release);
    }
    bool is_live() const noexcept {
        SocketState current = state();
        return current == SocketState::Established || current == SocketState::CloseWait;
    }

    BoundedByteQueue& tx() noexcept { return tx_queue_; }
    BoundedByteQueue& rx() noexcept { return rx_queue_; }
    const BoundedByteQueue& tx() const noexcept { return tx_queue_; }
    const BoundedByteQueue& rx() const noexcept { return rx_queue_; }

    StreamGate& gate() noexcept { return gate_; }
    const StreamGate& gate() const noexcept { return gate_; }

    // SK_PASS bytes sink (the normal-stack continuation observable by tests).
    void append_passed(ByteView bytes);
    void append_passed_message(const SkMsg& message);
    std::vector<Byte> take_passed();
    std::size_t passed_bytes() const noexcept { return passed_total_; }

private:
    std::uint64_t id_;
    Tuple4 tuple_;
    SocketConfig config_;
    std::atomic<SocketState> state_;
    BoundedByteQueue tx_queue_;
    BoundedByteQueue rx_queue_;
    StreamGate gate_;
    std::vector<Byte> passed_sink_;
    std::size_t passed_total_ = 0;
};

} // namespace skmap
