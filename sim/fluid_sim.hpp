#ifndef HPCC_FLUID_SIM_HPP
#define HPCC_FLUID_SIM_HPP

#include "hpcc/hpcc.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <numeric>
#include <vector>

namespace hpcc::sim {

struct SimConfig {
    uint64_t base_rtt_ns = 10000;
    uint64_t step_ns = 100;
    uint32_t blocks_per_rtt = 10;
    uint64_t bottleneck_bw = 10000000000ull;
    uint32_t bottleneck_hop_id = 10;
    uint32_t access_hop_count = 0;
    uint64_t access_bw = 20000000000ull;
    uint64_t w_min_bytes = 4096;
    uint64_t bdp_max_bytes = 1000000;
    uint64_t ai_step_bytes = 1024;
    uint64_t initial_window_bytes = 4096;
    uint32_t max_stage = 5;
    double eta = 1.0;
    double alpha = 0.5;
    double tail_fraction = 0.3;
};

struct FlowLifecycle {
    uint64_t start_cycle = 0;
    uint64_t stop_cycle = std::numeric_limits<uint64_t>::max();
};

struct FlowReport {
    double mean_window_bytes = 0.0;
    double final_window_bytes = 0.0;
    double mean_send_rate_bps = 0.0;
    uint64_t active_cycles = 0;
};

struct SimReport {
    uint64_t cycles = 0;
    double max_queue_bytes = 0.0;
    double mean_queue_tail = 0.0;
    double max_queue_tail = 0.0;
    double link_utilization_tail = 0.0;
    double jain_fairness = 0.0;
    double window_max_min_ratio = 0.0;
    std::vector<FlowReport> flows;
};

class FluidSim {
public:
    explicit FluidSim(SimConfig config = SimConfig{})
        : config_(config),
          steps_per_block_(
              config.base_rtt_ns / config.step_ns / config.blocks_per_rtt),
          service_per_step_(static_cast<double>(config.bottleneck_bw)
                            * static_cast<double>(config.step_ns) / 1.0e9) {}

    size_t addFlow(FlowLifecycle lifecycle = FlowLifecycle{}) {
        Config engine_config;
        engine_config.base_rtt_ns = config_.base_rtt_ns;
        engine_config.eta = config_.eta;
        engine_config.alpha = config_.alpha;
        engine_config.max_stage = config_.max_stage;
        engine_config.w_min_bytes = config_.w_min_bytes;
        engine_config.bdp_max_bytes = config_.bdp_max_bytes;
        engine_config.ai_step_bytes = config_.ai_step_bytes;
        engine_config.initial_window_bytes = config_.initial_window_bytes;

        FlowState flow;
        flow.engine = HpccEngine(engine_config);
        flow.lifecycle = lifecycle;
        flow.fractional_credit = 0.0;
        flow.sent_bytes = 0;
        flow.ack_seq = 0;
        flows_.push_back(std::move(flow));
        return flows_.size() - 1;
    }

    AckDecision injectAck(size_t flow_index, const IntHop* hops, size_t hop_count,
                          uint64_t seq, bool force_recompute = false) {
        return flows_[flow_index].engine.onAck(
            hops, hop_count, seq, force_recompute);
    }

    HpccEngine& engine(size_t flow_index) {
        return flows_[flow_index].engine;
    }

    void run(uint64_t cycles) {
        for (uint64_t cycle = 0; cycle < cycles; ++cycle) {
            runCycle(cycle);
        }
    }

    SimReport report() const {
        SimReport result;
        result.cycles = queue_trace_.size();
        if (result.cycles == 0) {
            return result;
        }

        for (uint64_t queue : queue_trace_) {
            result.max_queue_bytes =
                std::max(result.max_queue_bytes, static_cast<double>(queue));
        }

        uint64_t tail_start = static_cast<uint64_t>(
            static_cast<double>(result.cycles) * (1.0 - config_.tail_fraction));
        uint64_t tail_cycles = result.cycles - tail_start;

        double queue_sum = 0.0;
        double served_tail = 0.0;
        for (uint64_t cycle = tail_start; cycle < result.cycles; ++cycle) {
            queue_sum += static_cast<double>(queue_trace_[cycle]);
            result.max_queue_tail = std::max(
                result.max_queue_tail, static_cast<double>(queue_trace_[cycle]));
            served_tail += static_cast<double>(served_trace_[cycle]);
        }
        result.mean_queue_tail = queue_sum / static_cast<double>(tail_cycles);

        double capacity_tail = static_cast<double>(config_.bottleneck_bw)
                               * static_cast<double>(config_.base_rtt_ns) / 1.0e9
                               * static_cast<double>(tail_cycles);
        result.link_utilization_tail = served_tail / capacity_tail;

        double window_sum = 0.0;
        double window_sq_sum = 0.0;
        double min_window = std::numeric_limits<double>::infinity();
        double max_window = 0.0;
        size_t active_flows = 0;

        result.flows.reserve(flows_.size());
        for (const FlowState& flow : flows_) {
            FlowReport flow_report;
            uint64_t samples = 0;
            uint64_t window_total = 0;
            uint64_t sent_tail = 0;
            for (uint64_t cycle = tail_start; cycle < result.cycles; ++cycle) {
                if (!isActive(flow, cycle)) {
                    continue;
                }
                uint64_t window = flow.window_trace[cycle];
                window_total += window;
                sent_tail += flow.sent_trace[cycle];
                ++samples;
            }
            if (samples > 0) {
                flow_report.mean_window_bytes =
                    static_cast<double>(window_total) / static_cast<double>(samples);
                flow_report.mean_send_rate_bps =
                    static_cast<double>(sent_tail)
                    / (static_cast<double>(config_.base_rtt_ns) / 1.0e9)
                    / static_cast<double>(samples);
                flow_report.active_cycles = samples;
                window_sum += flow_report.mean_window_bytes;
                window_sq_sum += flow_report.mean_window_bytes
                                 * flow_report.mean_window_bytes;
                min_window = std::min(min_window, flow_report.mean_window_bytes);
                max_window = std::max(max_window, flow_report.mean_window_bytes);
                ++active_flows;
            }
            flow_report.final_window_bytes =
                static_cast<double>(flow.engine.windowBytes());
            result.flows.push_back(flow_report);
        }

        if (active_flows > 0 && window_sq_sum > 0.0) {
            result.jain_fairness =
                window_sum * window_sum
                / (static_cast<double>(active_flows) * window_sq_sum);
            result.window_max_min_ratio = max_window / min_window;
        }
        return result;
    }

    const std::vector<uint64_t>& queueTrace() const { return queue_trace_; }
    uint64_t switchTxBytes() const { return switch_tx_bytes_; }
    uint64_t cycleCount() const { return queue_trace_.size(); }
    const SimConfig& config() const { return config_; }

private:
    struct FlowState {
        HpccEngine engine{Config{}};
        FlowLifecycle lifecycle;
        double fractional_credit = 0.0;
        uint64_t sent_bytes = 0;
        uint64_t last_sent_marker = 0;
        uint64_t ack_seq = 0;
        std::vector<uint64_t> window_trace;
        std::vector<uint64_t> sent_trace;
    };

    bool isActive(const FlowState& flow, uint64_t cycle) const {
        return cycle >= flow.lifecycle.start_cycle
               && cycle < flow.lifecycle.stop_cycle;
    }

    void runCycle(uint64_t cycle) {
        uint64_t cycle_served = 0;
        uint64_t block_duration_ns =
            config_.base_rtt_ns / config_.blocks_per_rtt;

        for (uint32_t block = 0; block < config_.blocks_per_rtt; ++block) {
            uint64_t block_arrivals = 0;
            for (uint64_t step = 0; step < steps_per_block_; ++step) {
                uint64_t arrivals = 0;
                for (FlowState& flow : flows_) {
                    if (!isActive(flow, cycle)) {
                        continue;
                    }
                    flow.fractional_credit +=
                        static_cast<double>(flow.engine.windowBytes())
                        / static_cast<double>(config_.blocks_per_rtt
                                              * steps_per_block_);
                    uint64_t bytes =
                        static_cast<uint64_t>(flow.fractional_credit);
                    flow.fractional_credit -= static_cast<double>(bytes);
                    flow.sent_bytes += bytes;
                    arrivals += bytes;
                }

                queue_bytes_ += arrivals;
                block_arrivals += arrivals;
                double available =
                    static_cast<double>(queue_bytes_) + service_remainder_;
                uint64_t served = static_cast<uint64_t>(
                    std::min(available, service_per_step_));
                service_remainder_ = available - static_cast<double>(served);
                if (served > queue_bytes_) {
                    served = queue_bytes_;
                    service_remainder_ = 0.0;
                }
                queue_bytes_ -= served;
                switch_tx_bytes_ += served;
                cycle_served += served;
            }

            uint64_t now_ns = cycle * config_.base_rtt_ns
                              + (block + 1) * block_duration_ns;
            for (FlowState& flow : flows_) {
                if (!isActive(flow, cycle)) {
                    continue;
                }
                std::vector<IntHop> hops;
                for (uint32_t access = 0;
                     access < config_.access_hop_count; ++access) {
                    hops.push_back(IntHop{access + 1, flow.sent_bytes, 0,
                                          now_ns, config_.access_bw});
                }
                hops.push_back(IntHop{config_.bottleneck_hop_id,
                                      switch_tx_bytes_, queue_bytes_, now_ns,
                                      config_.bottleneck_bw});
                flow.engine.onAck(hops.data(), hops.size(), ++flow.ack_seq);
            }
        }

        for (FlowState& flow : flows_) {
            flow.sent_trace.push_back(isActive(flow, cycle)
                                          ? flow.sent_bytes - flow.last_sent_marker
                                          : 0);
            flow.last_sent_marker = flow.sent_bytes;
            flow.window_trace.push_back(
                isActive(flow, cycle) ? flow.engine.windowBytes() : 0);
        }

        queue_trace_.push_back(queue_bytes_);
        served_trace_.push_back(cycle_served);
    }

    SimConfig config_;
    uint64_t steps_per_block_;
    double service_per_step_;
    double service_remainder_ = 0.0;
    uint64_t queue_bytes_ = 0;
    uint64_t switch_tx_bytes_ = 0;
    std::vector<uint64_t> queue_trace_;
    std::vector<uint64_t> served_trace_;
    std::vector<FlowState> flows_;
};

}  // namespace hpcc::sim

#endif  // HPCC_FLUID_SIM_HPP
