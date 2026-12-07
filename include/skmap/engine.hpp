// SPDX-License-Identifier: MIT
//
// `SockmapEngine`: embeddable data-plane facade tying together sockmap /
// sockhash maps, socket lifecycle, the SK_MSG verdict state machine,
// cork/apply stream gates, bounded-queue backpressure with FIFO resume and
// the asynchronous redirect scheduler with A->B->A cycle / depth protection.
#pragma once

#include "skmap/policy.hpp"
#include "skmap/sock_map.hpp"
#include "skmap/socket.hpp"
#include "skmap/types.hpp"

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace skmap {

// Outcome of one `send` call. `status` is Ok for normal policy completion,
// Corked when bytes are held by a cork episode and Again when a redirect is
// queued behind a full destination queue.
struct SendResult {
    Status status = Status::Ok;
    std::size_t input_bytes = 0;
    std::size_t batches = 0;
    bool backpressured = false;
};

struct EngineStats {
    std::uint64_t send_calls = 0;
    std::uint64_t policy_invocations = 0;
    std::uint64_t pass_bytes = 0;
    std::uint64_t drop_bytes = 0;
    std::uint64_t redirect_bytes = 0;
    std::uint64_t deliveries_accepted = 0;
    std::uint64_t backpressure_pending = 0;
    std::uint64_t pending_resumed = 0;
    std::uint64_t pending_cancelled = 0;
    std::uint64_t redirect_lookup_miss = 0;
    std::uint64_t bindings_removed = 0;
    std::uint64_t apply_exempt_bytes = 0;
    std::uint64_t cork_episodes = 0;
    std::uint64_t cork_flushes = 0;
    std::uint64_t cork_overflow = 0;
    std::uint64_t cycles_detected = 0;
    std::uint64_t depth_limits = 0;
    std::uint64_t async_hops = 0;
    std::uint64_t chain_tasks = 0;
    std::uint64_t failed_deliveries = 0;
};

// Traversal state of one redirect chain: the socket ids already visited and
// the number of redirect hops taken.
struct ChainState {
    std::vector<std::uint64_t> path;
    int depth = 0;
};

// Detects A->B->A style recursive redirect cycles and enforces a maximum
// scheduling depth. The engine consults this before scheduling the next hop;
// a rejected hop is decoupled into a terminal asynchronous delivery.
class RedirectChainGuard {
public:
    explicit RedirectChainGuard(int max_depth = 8);

    int max_depth() const noexcept { return max_depth_; }
    void set_max_depth(int max_depth) noexcept { max_depth_ = max_depth; }

    bool is_cycle(const ChainState& chain, std::uint64_t next_socket) const noexcept;
    bool depth_exceeded(const ChainState& chain) const noexcept;

    // True when the next hop is allowed to keep the chain alive.
    bool allows(const ChainState& chain, std::uint64_t next_socket) const noexcept;

    ChainState advance(const ChainState& chain, std::uint64_t next_socket) const;

private:
    int max_depth_;
};

class SockmapEngine {
public:
    SockmapEngine();
    explicit SockmapEngine(SocketConfig default_config);

    // Socket / map construction and registration.
    std::shared_ptr<SkSocket> create_socket(const Tuple4& tuple, SocketConfig config = {});
    std::shared_ptr<SkSocket> socket(std::uint64_t id) const;
    std::size_t socket_count() const;

    // Close (TCP_CLOSE) or fail (Error) a socket: flush cork, atomically
    // unbind it from every registered map/hash and cancel pending redirects
    // targeting it. Idempotent; returns false if already terminal/unknown.
    bool close_socket(std::uint64_t id, SocketState reason = SocketState::TcpClose);
    bool fail_socket(std::uint64_t id) { return close_socket(id, SocketState::Error); }
    bool is_closed(std::uint64_t id) const;

    std::shared_ptr<SockMap> create_sockmap(std::size_t max_entries);
    std::shared_ptr<SockHash> create_sockhash();
    void register_map(std::shared_ptr<SockMap> map);
    void register_hash(std::shared_ptr<SockHash> hash);

    void set_policy(PolicyFn policy);
    const PolicyFn& policy() const noexcept;

    // Main SK_MSG write path. Runs the cork/apply gate, invokes the policy for
    // non-exempt batches and drives the async redirect scheduler to quiescence
    // for the tasks produced by this call.
    SendResult send(std::uint64_t socket_id, ByteView data);
    SendResult send(std::uint64_t socket_id, const std::vector<Byte>& data) {
        return send(socket_id, ByteView(data));
    }

    // Consumers freeing queue watermark space (automatically resumes FIFO
    // pending deliveries for that destination).
    std::size_t recv(std::uint64_t socket_id, MutableByteView output);
    std::vector<Byte> recv_all(std::uint64_t socket_id);
    std::size_t drain_tx(std::uint64_t socket_id, std::size_t count);
    std::vector<Byte> drain_tx_all(std::uint64_t socket_id);

    std::size_t queue_bytes(std::uint64_t socket_id, QueueKind kind) const;
    std::size_t pending_count(std::uint64_t socket_id, QueueKind kind) const;
    std::uint64_t apply_remaining(std::uint64_t socket_id) const;

    std::vector<Byte> take_passed(std::uint64_t socket_id);
    std::size_t passed_bytes(std::uint64_t socket_id) const;

    // Drain the asynchronous task queue and retry all backpressure pending
    // FIFO queues. Returns the number of scheduler tasks processed.
    std::size_t pump(std::size_t max_tasks = 100000);
    std::size_t scheduler_queue_size() const;

    // Explicit async hop-chain driver for recursive redirect scenarios.
    // Posts the initial Hop task; call `run()` to process the chain. The
    // chain guard breaks cycles/depth by converting the offending hop into a
    // terminal queue delivery, so processing always terminates.
    void begin_hop_chain(std::uint64_t start_socket, ByteView data);
    std::size_t run(std::size_t max_tasks = 100000);

    RedirectChainGuard& chain_guard() noexcept { return guard_; }
    const RedirectChainGuard& chain_guard() const noexcept { return guard_; }
    void set_chain_max_depth(int depth);

    EngineStats stats() const;
    void reset_stats();

    // Block until no scheduler tasks and no pending deliveries remain (or
    // timeout). Useful for threaded tests.
    bool wait_pending_drained(std::chrono::milliseconds timeout);

private:
    enum class TaskType { Deliver, Hop };
    struct Task {
        TaskType type = TaskType::Deliver;
        SkMsg message;
        std::uint64_t socket_id = 0;
        std::uint32_t flags = 0;
        ChainState chain;
        std::uint64_t sequence = 0;
    };
    struct DrainOutcome {
        std::size_t tasks = 0;
        bool pending_observed = false;
    };

    std::shared_ptr<SkSocket> find_socket_locked(std::uint64_t id) const;
    SendResult send_locked(std::shared_ptr<SkSocket> socket, ByteView data);
    SendResult process_batch_locked(std::shared_ptr<SkSocket> socket, SkMsg message,
                                   bool allow_cork);
    void execute_verdict_locked(std::shared_ptr<SkSocket> socket, SkMsg message,
                                const Verdict& verdict);
    void submit_deliver_locked(SkMsg message, std::uint64_t target, std::uint32_t flags);
    // Returns true when the delivery was placed on a backpressure pending FIFO.
    bool deliver_locked(SkMsg message, std::uint64_t target, std::uint32_t flags);
    std::size_t pump_destination_locked(SkSocket& socket, QueueKind kind);
    std::size_t pump_pending_all_locked();
    DrainOutcome drain_scheduler_locked(std::size_t budget);
    void process_hop_locked(Task& task);
    void flush_cork_on_close_locked(std::shared_ptr<SkSocket> socket);
    void unbind_all_maps_locked(std::uint64_t socket_id);
    void notify_waiters_locked();

    mutable std::mutex mutex_;
    std::condition_variable cv_;
    std::unordered_map<std::uint64_t, std::shared_ptr<SkSocket>> sockets_;
    std::vector<std::shared_ptr<SockMap>> maps_;
    std::vector<std::shared_ptr<SockHash>> hashes_;
    PolicyFn policy_;
    SocketConfig default_config_;
    RedirectChainGuard guard_;
    std::deque<Task> tasks_;
    std::uint64_t next_socket_id_ = 1;
    std::uint64_t next_sequence_ = 1;
    EngineStats stats_;
};

using Engine = SockmapEngine;

} // namespace skmap
