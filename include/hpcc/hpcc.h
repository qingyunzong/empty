#ifndef HPCC_HPCC_H
#define HPCC_HPCC_H

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace hpcc {

enum DegradeFlag : uint32_t {
    kEmptyInt = 1u << 0,
    kZeroBandwidth = 1u << 1,
    kZeroDeltaTime = 1u << 2,
    kTimestampWrap = 1u << 3,
    kCounterWrap = 1u << 4,
    kHopAdded = 1u << 5,
    kHopRemoved = 1u << 6,
    kDuplicateHop = 1u << 7,
    kHopTableFull = 1u << 8,
};

struct IntHop {
    uint32_t hop_id;
    uint64_t tx_bytes;
    uint64_t q_len;
    uint64_t ts_ns;
    uint64_t link_bw;
};

struct Config {
    uint64_t base_rtt_ns = 10000;
    double eta = 1.0;
    double alpha = 0.5;
    uint32_t max_stage = 5;
    uint32_t max_hops = 64;
    uint64_t w_min_bytes = 4096;
    uint64_t bdp_max_bytes = 1ull << 30;
    uint64_t ai_step_bytes = 4096;
    uint64_t initial_window_bytes = 4096;
    uint64_t timestamp_mask = 0;
    uint64_t tx_counter_mask = 0;
};

struct AckDecision {
    bool accepted = false;
    uint32_t degrade_flags = 0;
    size_t valid_hops = 0;
    double u_max = 0.0;
    double u_smoothed = 0.0;
    double window_bytes = 0.0;
    double ref_window_bytes = 0.0;
    bool ref_synced = false;
    bool overloaded = false;
    uint32_t stage = 0;
    uint64_t last_update_seq = 0;
};

struct Stats {
    uint64_t acks_accepted = 0;
    uint64_t acks_rejected = 0;
    uint64_t zero_dt_events = 0;
    uint64_t timestamp_wraps = 0;
    uint64_t counter_wraps = 0;
    uint64_t hops_added = 0;
    uint64_t hops_removed = 0;
    uint64_t duplicate_hops = 0;
    uint64_t congestion_events = 0;
    uint64_t ref_syncs = 0;
    double last_u_max = 0.0;
    double last_u = 0.0;
};

namespace detail {

constexpr double kNanosPerSecond = 1.0e9;
constexpr double kMinUtilization = 1.0e-12;

inline uint64_t wrapped_delta(uint64_t current, uint64_t previous, uint64_t mask) {
    uint64_t delta = current - previous;
    if (mask != 0) {
        delta &= mask;
    }
    return delta;
}

inline double clamp_window(double window, uint64_t w_min, uint64_t bdp_max) {
    if (window < static_cast<double>(w_min)) {
        return static_cast<double>(w_min);
    }
    if (window > static_cast<double>(bdp_max)) {
        return static_cast<double>(bdp_max);
    }
    return window;
}

struct HopState {
    uint32_t hop_id = 0;
    uint64_t prev_tx_bytes = 0;
    uint64_t prev_q_len = 0;
    uint64_t prev_ts_ns = 0;
    uint64_t link_bw = 0;
    double last_tx_rate = 0.0;
};

}  // namespace detail

class HpccEngine {
public:
    explicit HpccEngine(Config config = Config{})
        : config_(config),
          window_(static_cast<double>(config.initial_window_bytes)),
          ref_window_(static_cast<double>(config.initial_window_bytes)) {
        states_.reserve(config_.max_hops);
    }

    AckDecision onAck(const IntHop* hops, size_t hop_count, uint64_t ack_seq,
                      bool force_recompute = false) {
        AckDecision decision;
        decision.window_bytes = window_;
        decision.ref_window_bytes = ref_window_;
        decision.stage = stage_;
        decision.last_update_seq = last_update_seq_;

        if (hops == nullptr || hop_count == 0) {
            decision.degrade_flags = kEmptyInt;
            stats_.acks_rejected++;
            return decision;
        }

        std::vector<detail::HopState> next_states;
        next_states.reserve(config_.max_hops);

        uint32_t degrade_flags = 0;
        size_t valid_hops = 0;
        double u_max = 0.0;

        for (size_t i = 0; i < hop_count; ++i) {
            const IntHop& sample = hops[i];

            if (findState(next_states, sample.hop_id) != nullptr) {
                degrade_flags |= kDuplicateHop;
                stats_.duplicate_hops++;
                continue;
            }
            if (sample.link_bw == 0) {
                degrade_flags |= kZeroBandwidth;
                continue;
            }
            if (next_states.size() >= config_.max_hops) {
                degrade_flags |= kHopTableFull;
                continue;
            }

            const detail::HopState* previous = findState(states_, sample.hop_id);
            detail::HopState state;
            state.hop_id = sample.hop_id;
            state.link_bw = sample.link_bw;

            double tx_rate = 0.0;
            uint64_t q_reference = sample.q_len;

            if (previous == nullptr) {
                degrade_flags |= kHopAdded;
                stats_.hops_added++;
            } else {
                q_reference = std::min(sample.q_len, previous->prev_q_len);

                bool ts_wrapped = sample.ts_ns < previous->prev_ts_ns;
                bool tx_wrapped = sample.tx_bytes < previous->prev_tx_bytes;
                uint64_t delta_ts = detail::wrapped_delta(
                    sample.ts_ns, previous->prev_ts_ns, config_.timestamp_mask);
                uint64_t delta_tx = detail::wrapped_delta(
                    sample.tx_bytes, previous->prev_tx_bytes, config_.tx_counter_mask);
                ts_wrapped = ts_wrapped && delta_ts != 0;
                tx_wrapped = tx_wrapped && delta_tx != 0;

                if (ts_wrapped) {
                    degrade_flags |= kTimestampWrap;
                    stats_.timestamp_wraps++;
                }
                if (tx_wrapped) {
                    degrade_flags |= kCounterWrap;
                    stats_.counter_wraps++;
                }

                if (delta_ts == 0) {
                    degrade_flags |= kZeroDeltaTime;
                    stats_.zero_dt_events++;
                    tx_rate = previous->last_tx_rate;
                } else {
                    double dt_seconds =
                        static_cast<double>(delta_ts) / detail::kNanosPerSecond;
                    tx_rate = static_cast<double>(delta_tx) / dt_seconds;
                }
            }

            double rtt_seconds =
                static_cast<double>(config_.base_rtt_ns) / detail::kNanosPerSecond;
            double queue_denominator =
                static_cast<double>(sample.link_bw) * rtt_seconds;
            double queue_term =
                queue_denominator > 0.0
                    ? static_cast<double>(q_reference) / queue_denominator
                    : 0.0;
            double rate_term = tx_rate / static_cast<double>(sample.link_bw);
            double utilization = queue_term + rate_term;

            u_max = std::max(u_max, utilization);
            valid_hops++;

            state.prev_tx_bytes = sample.tx_bytes;
            state.prev_q_len = sample.q_len;
            state.prev_ts_ns = sample.ts_ns;
            state.last_tx_rate = tx_rate;
            next_states.push_back(state);
        }

        if (valid_hops == 0) {
            decision.degrade_flags = degrade_flags;
            stats_.acks_rejected++;
            return decision;
        }

        for (const detail::HopState& old_state : states_) {
            if (findState(next_states, old_state.hop_id) == nullptr) {
                degrade_flags |= kHopRemoved;
                stats_.hops_removed++;
            }
        }
        states_.swap(next_states);

        if (has_u_) {
            u_smoothed_ = (1.0 - config_.alpha) * u_smoothed_
                          + config_.alpha * u_max;
        } else {
            u_smoothed_ = u_max;
            has_u_ = true;
        }

        double effective_u = std::max(u_smoothed_, detail::kMinUtilization);
        bool overloaded = u_max >= config_.eta;
        double next_window;
        if (u_max <= 0.0) {
            next_window = ref_window_;
        } else {
            next_window = ref_window_ * config_.eta / effective_u;
        }
        if (!overloaded) {
            next_window += static_cast<double>(stage_)
                           * static_cast<double>(config_.ai_step_bytes);
        }
        next_window = detail::clamp_window(
            next_window, config_.w_min_bytes, config_.bdp_max_bytes);
        window_ = next_window;

        bool sync_reference =
            force_recompute || !synced_once_ || ack_seq > last_update_seq_;

        if (sync_reference) {
            ref_window_ = window_;
            last_update_seq_ = ack_seq;
            synced_once_ = true;
            stats_.ref_syncs++;

            if (overloaded) {
                stage_ = 0;
                non_overload_updates_ = 0;
                stats_.congestion_events++;
            } else {
                non_overload_updates_++;
                if (non_overload_updates_ >= config_.max_stage) {
                    non_overload_updates_ = 0;
                    stage_ = std::min(stage_ + 1u, config_.max_stage);
                }
            }
        }

        stats_.acks_accepted++;
        stats_.last_u_max = u_max;
        stats_.last_u = u_smoothed_;

        decision.accepted = true;
        decision.degrade_flags = degrade_flags;
        decision.valid_hops = valid_hops;
        decision.u_max = u_max;
        decision.u_smoothed = u_smoothed_;
        decision.window_bytes = window_;
        decision.ref_window_bytes = ref_window_;
        decision.ref_synced = sync_reference;
        decision.overloaded = overloaded;
        decision.stage = stage_;
        decision.last_update_seq = last_update_seq_;
        return decision;
    }

    double onLoss(uint64_t ack_seq) {
        window_ = detail::clamp_window(
            window_ * 0.5, config_.w_min_bytes, config_.bdp_max_bytes);
        ref_window_ = window_;
        stage_ = 0;
        non_overload_updates_ = 0;
        last_update_seq_ = ack_seq;
        synced_once_ = true;
        stats_.ref_syncs++;
        return window_;
    }

    void reset() {
        states_.clear();
        window_ = static_cast<double>(config_.initial_window_bytes);
        ref_window_ = static_cast<double>(config_.initial_window_bytes);
        u_smoothed_ = 0.0;
        has_u_ = false;
        stage_ = 0;
        non_overload_updates_ = 0;
        last_update_seq_ = 0;
        synced_once_ = false;
        stats_ = Stats{};
    }

    uint64_t windowBytes() const {
        return static_cast<uint64_t>(window_ + 0.5);
    }

    uint64_t referenceWindowBytes() const {
        return static_cast<uint64_t>(ref_window_ + 0.5);
    }

    double smoothedUtilization() const { return u_smoothed_; }
    uint32_t stage() const { return stage_; }
    uint64_t lastUpdateSeq() const { return last_update_seq_; }
    size_t trackedHops() const { return states_.size(); }
    const Config& config() const { return config_; }
    const Stats& stats() const { return stats_; }

private:
    static detail::HopState* findState(std::vector<detail::HopState>& states,
                                       uint32_t hop_id) {
        for (detail::HopState& state : states) {
            if (state.hop_id == hop_id) {
                return &state;
            }
        }
        return nullptr;
    }

    static const detail::HopState* findState(
        const std::vector<detail::HopState>& states, uint32_t hop_id) {
        for (const detail::HopState& state : states) {
            if (state.hop_id == hop_id) {
                return &state;
            }
        }
        return nullptr;
    }

    Config config_;
    std::vector<detail::HopState> states_;
    double window_;
    double ref_window_;
    double u_smoothed_ = 0.0;
    bool has_u_ = false;
    uint32_t stage_ = 0;
    uint32_t non_overload_updates_ = 0;
    uint64_t last_update_seq_ = 0;
    bool synced_once_ = false;
    Stats stats_;
};

}  // namespace hpcc

#endif  // HPCC_HPCC_H
