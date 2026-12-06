#ifndef PERFCOLLECT_ORDERED_EVENTS_HPP
#define PERFCOLLECT_ORDERED_EVENTS_HPP

#include "perfcollect/perf_event.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <queue>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace perfcollect {

// Per-CPU watermark merger.
//
// The safe watermark is min(latest observed timestamp) over all active CPUs.
// Events strictly below that watermark are immediately safe. Events exactly at
// the watermark are held until every active CPU has advanced past it. This is
// necessary for the (cpu, sequence) tie-break: a CPU may still have another
// record with the same timestamp behind its current frontier. The priority
// queue uses (timestamp, cpu, sequence) in that order, which is a strict total
// order as long as a producer never reuses (cpu, sequence).
//
// This class is intentionally single-threaded: one drainer owns the merger and
// calls push/drain. Each SPSC ring may be drained by that same thread or the
// resulting events may be handed to it by one coordinating thread.
class OrderedEvents {
public:
    explicit OrderedEvents(std::size_t cpu_count)
        : latest_(cpu_count, 0U),
          observed_(cpu_count, 0U),
          active_(cpu_count, 1U),
          active_count_(cpu_count) {
        if (cpu_count == 0U) {
            throw std::invalid_argument("OrderedEvents needs at least one CPU");
        }
    }

    void push(PerfEvent event) {
        const std::size_t cpu = static_cast<std::size_t>(event.cpu);
        validate_cpu(cpu);
        if (!is_known_record_type(event.type)) {
            throw std::invalid_argument("OrderedEvents received an unknown record type");
        }
        if (active_[cpu] == 0U) {
            throw std::logic_error("OrderedEvents received an event from an inactive CPU");
        }

        observe(cpu, event.timestamp);
        heap_.push(std::move(event));
    }

    // Observe a timestamp even when a ring iteration contains no record,
    // for example after draining a batch of only LOST records.
    void advance_cpu(std::uint32_t cpu, std::uint64_t timestamp) {
        const std::size_t index = static_cast<std::size_t>(cpu);
        validate_cpu(index);
        observe(index, timestamp);
    }

    // A CPU must be deactivated only after its ring has been drained and no
    // future push from that CPU is possible. Deactivation removes it from the
    // min() watermark calculation.
    void set_cpu_active(std::uint32_t cpu, bool active) {
        const std::size_t index = static_cast<std::size_t>(cpu);
        validate_cpu(index);
        const std::uint8_t next = active ? 1U : 0U;
        if (active_[index] == next) {
            return;
        }
        active_[index] = next;
        if (next != 0U) {
            ++active_count_;
        } else {
            --active_count_;
        }
    }

    bool cpu_active(std::uint32_t cpu) const {
        validate_cpu(static_cast<std::size_t>(cpu));
        return active_[static_cast<std::size_t>(cpu)] != 0U;
    }

    bool watermark_available() const {
        return compute_watermark(nullptr);
    }

    bool safe_watermark(std::uint64_t& watermark) const {
        return compute_watermark(&watermark);
    }

    template <typename Sink>
    std::size_t drain(Sink&& sink) {
        std::uint64_t watermark = 0;
        if (!compute_watermark(&watermark)) {
            return 0U;
        }

        std::size_t delivered = 0;
        while (!heap_.empty()) {
            const std::uint64_t timestamp = heap_.top().timestamp;
            if (timestamp > watermark) {
                break;
            }
            if (timestamp == watermark && !all_active_cpus_advanced_past(watermark)) {
                break;
            }
            deliver_top(sink);
            ++delivered;
        }
        return delivered;
    }

    // Call only when all CPUs have stopped producing. This drains the heap
    // without a watermark and still verifies the strict ordering invariant.
    template <typename Sink>
    std::size_t drain_all(Sink&& sink) {
        std::size_t delivered = 0;
        while (!heap_.empty()) {
            deliver_top(sink);
            ++delivered;
        }
        return delivered;
    }

    std::size_t queued() const noexcept { return heap_.size(); }
    std::size_t active_cpus() const noexcept { return active_count_; }
    std::uint64_t delivered() const noexcept { return delivered_; }
    std::uint64_t latest_observed(std::uint32_t cpu) const {
        validate_cpu(static_cast<std::size_t>(cpu));
        return latest_[static_cast<std::size_t>(cpu)];
    }

private:
    struct HeapGreater {
        bool operator()(const PerfEvent& left, const PerfEvent& right) const noexcept {
            if (left.timestamp != right.timestamp) {
                return left.timestamp > right.timestamp;
            }
            if (left.cpu != right.cpu) {
                return left.cpu > right.cpu;
            }
            return left.sequence > right.sequence;
        }
    };

    struct Key {
        std::uint64_t timestamp;
        std::uint32_t cpu;
        std::uint64_t sequence;
        std::uint32_t type;
        std::uint64_t id;
        std::uint64_t lost_count;
    };

    static bool key_less(const Key& key, const PerfEvent& event) noexcept {
        if (key.timestamp != event.timestamp) {
            return key.timestamp < event.timestamp;
        }
        if (key.cpu != event.cpu) {
            return key.cpu < event.cpu;
        }
        return key.sequence < event.sequence;
    }

    void validate_cpu(std::size_t cpu) const {
        if (cpu >= latest_.size()) {
            throw std::out_of_range("CPU id is outside OrderedEvents range");
        }
    }

    void observe(std::size_t cpu, std::uint64_t timestamp) noexcept {
        if (observed_[cpu] == 0U || timestamp > latest_[cpu]) {
            latest_[cpu] = timestamp;
        }
        observed_[cpu] = 1U;
    }

    bool compute_watermark(std::uint64_t* result) const noexcept {
        if (active_count_ == 0U) {
            if (result != nullptr) {
                *result = UINT64_MAX;
            }
            return true;
        }

        std::uint64_t minimum = UINT64_MAX;
        for (std::size_t cpu = 0; cpu < latest_.size(); ++cpu) {
            if (active_[cpu] == 0U) {
                continue;
            }
            if (observed_[cpu] == 0U) {
                return false;
            }
            if (latest_[cpu] < minimum) {
                minimum = latest_[cpu];
            }
        }
        if (result != nullptr) {
            *result = minimum;
        }
        return true;
    }

    bool all_active_cpus_advanced_past(std::uint64_t timestamp) const noexcept {
        for (std::size_t cpu = 0; cpu < latest_.size(); ++cpu) {
            if (active_[cpu] != 0U && latest_[cpu] <= timestamp) {
                return false;
            }
        }
        return true;
    }

    template <typename Sink>
    void deliver_top(Sink&& sink) {
        const PerfEvent& event = heap_.top();
        if (last_key_.has_value() &&
            !key_less(*last_key_, event)) {
            throw std::logic_error(
                "OrderedEvents detected a duplicate or non-monotonic event key: last=(" +
                std::to_string(last_key_->timestamp) + "," +
                std::to_string(last_key_->cpu) + "," +
                std::to_string(last_key_->sequence) + ",type=" +
                std::to_string(last_key_->type) + ",id=" +
                std::to_string(last_key_->id) + ",lost=" +
                std::to_string(last_key_->lost_count) + ") next=(" +
                std::to_string(event.timestamp) + "," +
                std::to_string(event.cpu) + "," +
                std::to_string(event.sequence) + ",type=" +
                std::to_string(event.type) + ",id=" +
                std::to_string(event.id) + ",lost=" +
                std::to_string(event.lost_count) + ")");
        }

        sink(static_cast<const PerfEvent&>(event));
        last_key_ = Key{event.timestamp,
                        event.cpu,
                        event.sequence,
                        event.type,
                        event.id,
                        event.lost_count};
        heap_.pop();
        ++delivered_;
    }

    std::priority_queue<PerfEvent, std::vector<PerfEvent>, HeapGreater> heap_;
    std::vector<std::uint64_t> latest_;
    std::vector<std::uint8_t> observed_;
    std::vector<std::uint8_t> active_;
    std::size_t active_count_;
    std::optional<Key> last_key_;
    std::uint64_t delivered_ = 0;
};

} // namespace perfcollect

#endif
