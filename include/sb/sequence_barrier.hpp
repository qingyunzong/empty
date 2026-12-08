#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <set>
#include <stdexcept>
#include <utility>
#include <variant>
#include <vector>

namespace sb {

using Sequence = std::uint64_t;

inline constexpr Sequence kFirstSequence = 1;

class SequenceBarrier {
public:
    explicit SequenceBarrier(Sequence initial_visible = 0,
                             Sequence initial_next_allocation = kFirstSequence) noexcept
        : next_allocation_(initial_next_allocation), visible_(initial_visible) {}

    SequenceBarrier(const SequenceBarrier&) = delete;
    SequenceBarrier& operator=(const SequenceBarrier&) = delete;

    Sequence allocate() noexcept {
        return next_allocation_.fetch_add(1, std::memory_order_relaxed);
    }

    Sequence next_allocation() const noexcept {
        return next_allocation_.load(std::memory_order_relaxed);
    }

    Sequence allocated_count() const noexcept {
        const Sequence next = next_allocation();
        return next >= kFirstSequence ? next - kFirstSequence : 0;
    }

    Sequence visible() const noexcept {
        return visible_.load(std::memory_order_acquire);
    }

    bool is_visible(Sequence sequence) const noexcept {
        return sequence != 0 && sequence <= visible();
    }

    Sequence publish(Sequence sequence) {
        if (sequence == 0) {
            throw std::invalid_argument("sequence numbers start at one");
        }

        std::unique_lock lock(mutex_);
        const Sequence current = visible_.load(std::memory_order_relaxed);
        if (sequence <= current) {
            return current;
        }

        pending_.insert(sequence);
        advance_locked();
        return visible_.load(std::memory_order_acquire);
    }

    Sequence complete(Sequence sequence) {
        return publish(sequence);
    }

    Sequence discard(Sequence sequence) {
        return publish(sequence);
    }

    bool wait_until_visible(Sequence target) {
        std::unique_lock lock(mutex_);
        cv_.wait(lock, [&] {
            return visible_.load(std::memory_order_acquire) >= target || closed_;
        });
        return visible_.load(std::memory_order_acquire) >= target;
    }

    template <typename Rep, typename Period>
    bool wait_for_visible(Sequence target,
                          const std::chrono::duration<Rep, Period>& timeout) {
        std::unique_lock lock(mutex_);
        if (visible_.load(std::memory_order_acquire) >= target) {
            return true;
        }
        return cv_.wait_for(lock, timeout, [&] {
            return visible_.load(std::memory_order_acquire) >= target || closed_;
        });
    }

    void close() noexcept {
        {
            std::lock_guard lock(mutex_);
            closed_ = true;
        }
        cv_.notify_all();
    }

    bool closed() const noexcept {
        std::lock_guard lock(mutex_);
        return closed_;
    }

    std::size_t pending_count() const {
        std::lock_guard lock(mutex_);
        return pending_.size();
    }

    std::vector<Sequence> pending_sequences() const {
        std::lock_guard lock(mutex_);
        return std::vector<Sequence>(pending_.begin(), pending_.end());
    }

    bool check_invariant() const {
        std::lock_guard lock(mutex_);
        const Sequence current = visible_.load(std::memory_order_relaxed);
        for (Sequence sequence : pending_) {
            if (sequence <= current) {
                return false;
            }
        }
        return pending_.empty() || *pending_.begin() > current + 1;
    }

    void reset(Sequence visible, Sequence next_allocation) noexcept {
        std::lock_guard lock(mutex_);
        pending_.clear();
        closed_ = false;
        visible_.store(visible, std::memory_order_release);
        next_allocation_.store(next_allocation, std::memory_order_relaxed);
        cv_.notify_all();
    }

private:
    void advance_locked() {
        Sequence current = visible_.load(std::memory_order_relaxed);
        bool advanced = false;

        while (true) {
            const Sequence next = current + 1;
            if (next == 0) {
                break;
            }

            auto it = pending_.find(next);
            if (it == pending_.end()) {
                break;
            }

            pending_.erase(it);
            current = next;
            advanced = true;
        }

        if (advanced) {
            visible_.store(current, std::memory_order_release);
            cv_.notify_all();
        }
    }

    mutable std::mutex mutex_;
    std::condition_variable cv_;
    std::atomic<Sequence> next_allocation_;
    std::atomic<Sequence> visible_;
    std::set<Sequence> pending_;
    bool closed_ = false;
};

class [[nodiscard]] SequenceLease {
public:
    explicit SequenceLease(SequenceBarrier& barrier)
        : barrier_(barrier), sequence_(barrier.allocate()) {}

    ~SequenceLease() {
        if (!terminal_) {
            barrier_.discard(sequence_);
        }
    }

    SequenceLease(const SequenceLease&) = delete;
    SequenceLease& operator=(const SequenceLease&) = delete;

    Sequence sequence() const noexcept {
        return sequence_;
    }

    void publish() {
        if (!terminal_) {
            barrier_.publish(sequence_);
            terminal_ = true;
        }
    }

    void discard() {
        if (!terminal_) {
            barrier_.discard(sequence_);
            terminal_ = true;
        }
    }

    bool terminal() const noexcept {
        return terminal_;
    }

private:
    SequenceBarrier& barrier_;
    Sequence sequence_;
    bool terminal_ = false;
};

} // namespace sb
