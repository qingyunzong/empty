// SPDX-License-Identifier: MIT
#include "skmap/engine.hpp"

#include <algorithm>
#include <utility>

namespace skmap {

RedirectChainGuard::RedirectChainGuard(int max_depth)
    : max_depth_(max_depth < 0 ? 0 : max_depth) {}

bool RedirectChainGuard::is_cycle(const ChainState& chain,
                                  std::uint64_t next_socket) const noexcept {
    return std::find(chain.path.begin(), chain.path.end(), next_socket) != chain.path.end();
}

bool RedirectChainGuard::depth_exceeded(const ChainState& chain) const noexcept {
    return chain.depth >= max_depth_;
}

bool RedirectChainGuard::allows(const ChainState& chain,
                               std::uint64_t next_socket) const noexcept {
    return !is_cycle(chain, next_socket) && !depth_exceeded(chain);
}

ChainState RedirectChainGuard::advance(const ChainState& chain,
                                      std::uint64_t next_socket) const {
    ChainState next = chain;
    next.path.push_back(next_socket);
    next.depth = chain.depth + 1;
    return next;
}

SockmapEngine::SockmapEngine() : default_config_(SocketConfig{}), guard_(default_config_.chain_max_depth) {}

SockmapEngine::SockmapEngine(SocketConfig config)
    : default_config_(std::move(config)), guard_(default_config_.chain_max_depth) {}

std::shared_ptr<SkSocket> SockmapEngine::create_socket(const Tuple4& tuple,
                                                       SocketConfig config) {
    std::lock_guard<std::mutex> lock(mutex_);
    const std::uint64_t id = next_socket_id_++;
    auto socket = std::make_shared<SkSocket>(id, tuple, config);
    sockets_.emplace(id, socket);
    return socket;
}

std::shared_ptr<SkSocket> SockmapEngine::socket(std::uint64_t id) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return find_socket_locked(id);
}

std::size_t SockmapEngine::socket_count() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return sockets_.size();
}

std::shared_ptr<SkSocket> SockmapEngine::find_socket_locked(std::uint64_t id) const {
    auto it = sockets_.find(id);
    return it == sockets_.end() ? nullptr : it->second;
}

std::shared_ptr<SockMap> SockmapEngine::create_sockmap(std::size_t max_entries) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto map = std::make_shared<SockMap>(max_entries);
    maps_.push_back(map);
    return map;
}

std::shared_ptr<SockHash> SockmapEngine::create_sockhash() {
    std::lock_guard<std::mutex> lock(mutex_);
    auto hash = std::make_shared<SockHash>();
    hashes_.push_back(hash);
    return hash;
}

void SockmapEngine::register_map(std::shared_ptr<SockMap> map) {
    if (map == nullptr) {
        return;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    maps_.push_back(std::move(map));
}

void SockmapEngine::register_hash(std::shared_ptr<SockHash> hash) {
    if (hash == nullptr) {
        return;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    hashes_.push_back(std::move(hash));
}

void SockmapEngine::set_policy(PolicyFn policy) {
    std::lock_guard<std::mutex> lock(mutex_);
    policy_ = std::move(policy);
}

const PolicyFn& SockmapEngine::policy() const noexcept {
    return policy_;
}

bool SockmapEngine::is_closed(std::uint64_t id) const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::shared_ptr<SkSocket> socket = find_socket_locked(id);
    if (socket == nullptr) {
        return true;
    }
    const SocketState state = socket->state();
    return state == SocketState::TcpClose || state == SocketState::Error;
}

std::size_t SockmapEngine::queue_bytes(std::uint64_t id, QueueKind kind) const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::shared_ptr<SkSocket> socket = find_socket_locked(id);
    if (socket == nullptr) {
        return 0;
    }
    return kind == QueueKind::Rx ? socket->rx().bytes() : socket->tx().bytes();
}

std::size_t SockmapEngine::pending_count(std::uint64_t id, QueueKind kind) const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::shared_ptr<SkSocket> socket = find_socket_locked(id);
    if (socket == nullptr) {
        return 0;
    }
    return kind == QueueKind::Rx ? socket->rx().pending_count() : socket->tx().pending_count();
}

std::uint64_t SockmapEngine::apply_remaining(std::uint64_t id) const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::shared_ptr<SkSocket> socket = find_socket_locked(id);
    return socket == nullptr ? 0 : socket->gate().apply_remaining;
}

std::vector<Byte> SockmapEngine::take_passed(std::uint64_t id) {
    std::lock_guard<std::mutex> lock(mutex_);
    std::shared_ptr<SkSocket> socket = find_socket_locked(id);
    return socket == nullptr ? std::vector<Byte>{} : socket->take_passed();
}

std::size_t SockmapEngine::passed_bytes(std::uint64_t id) const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::shared_ptr<SkSocket> socket = find_socket_locked(id);
    return socket == nullptr ? 0 : socket->passed_bytes();
}

EngineStats SockmapEngine::stats() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return stats_;
}

void SockmapEngine::reset_stats() {
    std::lock_guard<std::mutex> lock(mutex_);
    stats_ = EngineStats{};
}

void SockmapEngine::set_chain_max_depth(int depth) {
    std::lock_guard<std::mutex> lock(mutex_);
    guard_.set_max_depth(depth);
}

std::size_t SockmapEngine::scheduler_queue_size() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return tasks_.size();
}

bool SockmapEngine::wait_pending_drained(std::chrono::milliseconds timeout) {
    std::unique_lock<std::mutex> lock(mutex_);
    return cv_.wait_for(lock, timeout, [this]() {
        if (!tasks_.empty()) {
            return false;
        }
        for (const auto& entry : sockets_) {
            const SkSocket& socket = *entry.second;
            if (socket.tx().has_pending() || socket.rx().has_pending()) {
                return false;
            }
        }
        return true;
    });
}

void SockmapEngine::notify_waiters_locked() {
    cv_.notify_all();
}

SendResult SockmapEngine::send(std::uint64_t socket_id, ByteView data) {
    std::lock_guard<std::mutex> lock(mutex_);
    std::shared_ptr<SkSocket> socket = find_socket_locked(socket_id);
    if (socket == nullptr) {
        return SendResult{Status::NotFound, data.size(), 0, false};
    }
    SendResult result = send_locked(socket, data);
    DrainOutcome outcome = drain_scheduler_locked(1000000);
    pump_pending_all_locked();
    if (outcome.pending_observed) {
        result.backpressured = true;
        if (result.status == Status::Ok) {
            result.status = Status::Again;
        }
    }
    notify_waiters_locked();
    return result;
}

SendResult SockmapEngine::send_locked(std::shared_ptr<SkSocket> socket, ByteView data) {
    SendResult result;
    result.input_bytes = data.size();
    ++stats_.send_calls;

    if (!socket->is_live()) {
        result.status = Status::Closed;
        return result;
    }
    if (data.empty()) {
        result.status = Status::Ok;
        return result;
    }

    StreamGate& gate = socket->gate();

    // Cork episode: accumulate half packets until the threshold is reached.
    if (gate.cork_active) {
        const std::size_t merged_size = gate.cork_buffer.size() + data.size();
        if (merged_size > socket->config().cork_max_bytes) {
            ++stats_.cork_overflow;
            gate.cork_buffer.insert(gate.cork_buffer.end(), data.begin(), data.end());
            std::vector<Byte> batch = std::move(gate.cork_buffer);
            gate.cork_buffer.clear();
            gate.cork_active = false;
            gate.cork_target = 0;
            SkMsg message(std::move(batch));
            result.batches = 1;
            SendResult flushed = process_batch_locked(socket, std::move(message), false);
            flushed.input_bytes = data.size();
            flushed.status = Status::Overflow;
            return flushed;
        }

        gate.cork_buffer.insert(gate.cork_buffer.end(), data.begin(), data.end());
        const std::uint64_t buffered = static_cast<std::uint64_t>(gate.cork_buffer.size());
        if (buffered >= gate.cork_target) {
            std::vector<Byte> batch = std::move(gate.cork_buffer);
            gate.cork_buffer.clear();
            gate.cork_active = false;
            gate.cork_target = 0;
            ++stats_.cork_flushes;
            SkMsg message(std::move(batch));
            result.batches = 1;
            return process_batch_locked(socket, std::move(message), true);
        }
        result.status = Status::Corked;
        return result;
    }

    // Apply exemption: the first `apply_remaining` bytes reuse the cached
    // verdict without invoking the policy; the budget decrements across sends
    // and a partial cover splits the write exactly at the budget boundary.
    if (gate.apply_remaining > 0 && gate.has_cached_verdict) {
        const std::uint64_t covered64 =
            std::min(gate.apply_remaining, static_cast<std::uint64_t>(data.size()));
        const std::size_t covered = static_cast<std::size_t>(covered64);
        if (covered > 0) {
            SkMsg exempt_message(data.subspan(0, covered));
            stats_.apply_exempt_bytes += covered64;
            gate.apply_remaining -= covered64;
            result.batches += 1;
            execute_verdict_locked(socket, std::move(exempt_message), gate.cached_verdict);
            data = data.subspan(covered);
        }
        if (data.empty()) {
            result.status = Status::Ok;
            return result;
        }
    }

    SkMsg message(data);
    result.batches += 1;
    return process_batch_locked(socket, std::move(message), true);
}

SendResult SockmapEngine::process_batch_locked(std::shared_ptr<SkSocket> socket,
                                              SkMsg message, bool allow_cork) {
    SendResult result;
    result.input_bytes = message.size();

    Verdict verdict = Verdict::pass();
    if (policy_) {
        ++stats_.policy_invocations;
        VerdictContext context{message, *socket};
        verdict = policy_(context);
    }

    const std::uint64_t apply_request = message.take_apply_request();
    const std::uint64_t cork_request = message.take_cork_request();

    bool cork_hold = false;
    if (allow_cork && cork_request != 0 && message.size() < cork_request) {
        StreamGate& gate = socket->gate();
        const std::size_t would_be = gate.cork_buffer.size() + message.size();
        if (would_be <= socket->config().cork_max_bytes) {
            const std::vector<Byte> bytes = message.to_vector();
            gate.cork_buffer.insert(gate.cork_buffer.end(), bytes.begin(), bytes.end());
            gate.cork_target = cork_request;
            gate.cork_active = true;
            ++stats_.cork_episodes;
            cork_hold = true;
        } else {
            ++stats_.cork_overflow;
        }
    }

    if (cork_hold) {
        result.status = Status::Corked;
        return result;
    }

    execute_verdict_locked(socket, std::move(message), verdict);

    if (apply_request != 0) {
        StreamGate& gate = socket->gate();
        gate.apply_remaining = apply_request;
        gate.cached_verdict = verdict;
        gate.has_cached_verdict = true;
    }

    result.status = Status::Ok;
    return result;
}

void SockmapEngine::execute_verdict_locked(std::shared_ptr<SkSocket> socket,
                                           SkMsg message, const Verdict& verdict) {
    const std::size_t length = message.size();
    if (verdict.action == SK_PASS) {
        stats_.pass_bytes += static_cast<std::uint64_t>(length);
        socket->append_passed_message(message);
        return;
    }
    if (verdict.action == SK_DROP) {
        stats_.drop_bytes += static_cast<std::uint64_t>(length);
        if (verdict.lookup_failed) {
            ++stats_.redirect_lookup_miss;
        }
        return;
    }
    if (verdict.action == SK_REDIRECT) {
        stats_.redirect_bytes += static_cast<std::uint64_t>(length);
        if (verdict.target_socket == 0) {
            ++stats_.failed_deliveries;
            return;
        }
        submit_deliver_locked(std::move(message), verdict.target_socket, verdict.flags);
        return;
    }
    // Unknown verdict codes are conservatively dropped.
    stats_.drop_bytes += static_cast<std::uint64_t>(length);
}

void SockmapEngine::submit_deliver_locked(SkMsg message, std::uint64_t target,
                                         std::uint32_t flags) {
    Task task;
    task.type = TaskType::Deliver;
    task.message = std::move(message);
    task.socket_id = target;
    task.flags = flags;
    task.sequence = next_sequence_++;
    tasks_.push_back(std::move(task));
}

bool SockmapEngine::deliver_locked(SkMsg message, std::uint64_t target,
                                 std::uint32_t flags) {
    std::shared_ptr<SkSocket> destination = find_socket_locked(target);
    if (destination == nullptr || !destination->is_live()) {
        ++stats_.failed_deliveries;
        return false;
    }

    const QueueKind kind = (flags & BPF_F_INGRESS) != 0 ? QueueKind::Rx : QueueKind::Tx;
    BoundedByteQueue& queue = (kind == QueueKind::Rx) ? destination->rx() : destination->tx();
    const BoundedByteQueue::SubmitResult result =
        queue.submit(std::move(message), next_sequence_++, 0);
    if (result == BoundedByteQueue::SubmitResult::Accepted) {
        ++stats_.deliveries_accepted;
        return false;
    }
    ++stats_.backpressure_pending;
    return true;
}

std::size_t SockmapEngine::pump_destination_locked(SkSocket& socket, QueueKind kind) {
    BoundedByteQueue& queue = (kind == QueueKind::Rx) ? socket.rx() : socket.tx();
    const std::size_t resumed = queue.pump_pending();
    stats_.pending_resumed += static_cast<std::uint64_t>(resumed);
    return resumed;
}

std::size_t SockmapEngine::pump_pending_all_locked() {
    std::size_t resumed = 0;
    for (const auto& entry : sockets_) {
        SkSocket& socket = *entry.second;
        resumed += pump_destination_locked(socket, QueueKind::Tx);
        resumed += pump_destination_locked(socket, QueueKind::Rx);
    }
    return resumed;
}

SockmapEngine::DrainOutcome SockmapEngine::drain_scheduler_locked(std::size_t budget) {
    DrainOutcome outcome;
    while (!tasks_.empty() && outcome.tasks < budget) {
        Task task = std::move(tasks_.front());
        tasks_.pop_front();
        ++outcome.tasks;

        if (task.type == TaskType::Deliver) {
            if (deliver_locked(std::move(task.message), task.socket_id, task.flags)) {
                outcome.pending_observed = true;
            }
            continue;
        }
        process_hop_locked(task);
    }
    return outcome;
}

void SockmapEngine::process_hop_locked(Task& task) {
    std::shared_ptr<SkSocket> socket = find_socket_locked(task.socket_id);
    if (socket == nullptr) {
        ++stats_.failed_deliveries;
        return;
    }

    Verdict verdict = Verdict::pass();
    if (policy_) {
        ++stats_.policy_invocations;
        VerdictContext context{task.message, *socket};
        verdict = policy_(context);
    }
    task.message.clear_requests();

    const std::size_t length = task.message.size();
    if (verdict.action == SK_PASS) {
        stats_.pass_bytes += static_cast<std::uint64_t>(length);
        socket->append_passed_message(task.message);
        return;
    }
    if (verdict.action == SK_DROP) {
        stats_.drop_bytes += static_cast<std::uint64_t>(length);
        if (verdict.lookup_failed) {
            ++stats_.redirect_lookup_miss;
        }
        return;
    }
    if (verdict.action != SK_REDIRECT || verdict.target_socket == 0) {
        stats_.drop_bytes += static_cast<std::uint64_t>(length);
        return;
    }

    const std::uint64_t target = verdict.target_socket;
    const std::uint32_t flags = verdict.flags;
    stats_.redirect_bytes += static_cast<std::uint64_t>(length);

    if (guard_.allows(task.chain, target)) {
        Task next;
        next.type = TaskType::Hop;
        next.message = std::move(task.message);
        next.socket_id = target;
        next.flags = flags;
        next.chain = guard_.advance(task.chain, target);
        next.sequence = next_sequence_++;
        ++stats_.async_hops;
        tasks_.push_back(std::move(next));
        return;
    }

    if (guard_.is_cycle(task.chain, target)) {
        ++stats_.cycles_detected;
    } else {
        ++stats_.depth_limits;
    }
    // Decouple the rejected chain edge into a terminal async delivery.
    submit_deliver_locked(std::move(task.message), target, flags);
}

std::size_t SockmapEngine::pump(std::size_t max_tasks) {
    std::lock_guard<std::mutex> lock(mutex_);
    const DrainOutcome outcome = drain_scheduler_locked(max_tasks);
    pump_pending_all_locked();
    notify_waiters_locked();
    return outcome.tasks;
}

std::size_t SockmapEngine::run(std::size_t max_tasks) {
    std::lock_guard<std::mutex> lock(mutex_);
    const DrainOutcome outcome = drain_scheduler_locked(max_tasks);
    pump_pending_all_locked();
    notify_waiters_locked();
    return outcome.tasks;
}

void SockmapEngine::begin_hop_chain(std::uint64_t start_socket, ByteView data) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (find_socket_locked(start_socket) == nullptr) {
        return;
    }
    Task task;
    task.type = TaskType::Hop;
    task.message = SkMsg(data);
    task.socket_id = start_socket;
    task.chain.path.push_back(start_socket);
    task.chain.depth = 0;
    task.sequence = next_sequence_++;
    tasks_.push_back(std::move(task));
}

std::size_t SockmapEngine::recv(std::uint64_t socket_id, MutableByteView output) {
    std::lock_guard<std::mutex> lock(mutex_);
    std::shared_ptr<SkSocket> socket = find_socket_locked(socket_id);
    if (socket == nullptr) {
        return 0;
    }
    const std::size_t read_count = socket->rx().read(output);
    if (read_count > 0) {
        pump_destination_locked(*socket, QueueKind::Rx);
        notify_waiters_locked();
    }
    return read_count;
}

std::vector<Byte> SockmapEngine::recv_all(std::uint64_t socket_id) {
    std::lock_guard<std::mutex> lock(mutex_);
    std::shared_ptr<SkSocket> socket = find_socket_locked(socket_id);
    if (socket == nullptr) {
        return {};
    }
    std::vector<Byte> result = socket->rx().drain_all();
    if (!result.empty()) {
        pump_destination_locked(*socket, QueueKind::Rx);
        notify_waiters_locked();
    }
    return result;
}

std::size_t SockmapEngine::drain_tx(std::uint64_t socket_id, std::size_t count) {
    std::lock_guard<std::mutex> lock(mutex_);
    std::shared_ptr<SkSocket> socket = find_socket_locked(socket_id);
    if (socket == nullptr) {
        return 0;
    }
    const std::size_t consumed = socket->tx().discard(count);
    if (consumed > 0) {
        pump_destination_locked(*socket, QueueKind::Tx);
        notify_waiters_locked();
    }
    return consumed;
}

std::vector<Byte> SockmapEngine::drain_tx_all(std::uint64_t socket_id) {
    std::lock_guard<std::mutex> lock(mutex_);
    std::shared_ptr<SkSocket> socket = find_socket_locked(socket_id);
    if (socket == nullptr) {
        return {};
    }
    std::vector<Byte> result = socket->tx().drain_all();
    if (!result.empty()) {
        pump_destination_locked(*socket, QueueKind::Tx);
        notify_waiters_locked();
    }
    return result;
}

void SockmapEngine::flush_cork_on_close_locked(std::shared_ptr<SkSocket> socket) {
    StreamGate& gate = socket->gate();
    if (gate.cork_buffer.empty()) {
        gate.cork_active = false;
        gate.cork_target = 0;
        return;
    }
    std::vector<Byte> batch = std::move(gate.cork_buffer);
    gate.cork_buffer.clear();
    gate.cork_active = false;
    gate.cork_target = 0;
    ++stats_.cork_flushes;
    SkMsg message(std::move(batch));
    process_batch_locked(socket, std::move(message), false);
    drain_scheduler_locked(1000000);
    pump_pending_all_locked();
}

void SockmapEngine::unbind_all_maps_locked(std::uint64_t socket_id) {
    std::size_t removed = 0;
    for (const std::shared_ptr<SockMap>& map : maps_) {
        removed += map->unbind_socket(socket_id);
    }
    for (const std::shared_ptr<SockHash>& hash : hashes_) {
        removed += hash->unbind_socket(socket_id);
    }
    stats_.bindings_removed += static_cast<std::uint64_t>(removed);
}

bool SockmapEngine::close_socket(std::uint64_t id, SocketState reason) {
    std::lock_guard<std::mutex> lock(mutex_);
    std::shared_ptr<SkSocket> socket = find_socket_locked(id);
    if (socket == nullptr) {
        return false;
    }
    const SocketState current = socket->state();
    if (current == SocketState::TcpClose || current == SocketState::Error) {
        return false;
    }

    flush_cork_on_close_locked(socket);
    unbind_all_maps_locked(id);

    const std::size_t cancelled = socket->rx().clear_all() + socket->tx().clear_all();
    stats_.pending_cancelled += static_cast<std::uint64_t>(cancelled);

    socket->set_state(reason);
    sockets_.erase(id);
    notify_waiters_locked();
    return true;
}

} // namespace skmap
