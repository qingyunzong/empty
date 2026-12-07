#pragma once

#include "fgw/time.hpp"

#include <stdexcept>

namespace fgw {

// Five-state instance lifecycle. Every serving instance visits the chain
// Cold -> Starting -> Ready -> Draining -> Terminated (the transition log
// exposed through Listener makes the chain observable).
enum class InstanceState : int {
    Cold = 0,
    Starting = 1,
    Ready = 2,
    Draining = 3,
    Terminated = 4,
};

const char* instanceStateName(InstanceState state);

// Terminal/transient status of a proxied request.
enum class RequestStatus : int {
    Queued = 0,
    Dispatched = 1,
    Completed = 2,
    TimedOut = 3,
    Rejected = 4,
};

const char* requestStatusName(RequestStatus status);

struct Config {
    // Preferred per-instance concurrency: used by lightest-load routing and
    // by the coalesced scale target ceil(queued / soft_concurrency).
    int soft_concurrency = 4;

    // Absolute in-flight red line: a Ready instance never receives a request
    // once in_flight == hard_concurrency. Must be >= soft_concurrency.
    int hard_concurrency = 8;

    // Hard ceiling on live function instances (cold slots are truncated to
    // this bound).
    int max_instances = 16;

    // Baseline warm replicas kept at construction; 0 allows full scale-to-zero.
    int min_warm_instances = 0;

    // Bounded proxy queue capacity (requests).
    int queue_capacity = 256;

    // Independent per-request queue wait timeout line.
    Time queue_wait_timeout = ms(3000);

    // T_cold: virtual time from cold slot creation to Ready.
    Time cold_start_duration = ms(1500);

    // Idle grace countdown before scale-to-zero drain starts.
    Time idle_grace_period = seconds(10);

    // Short arrival-rate observation window for the EWMA predictor.
    Time rate_window = seconds(1);

    // EWMA smoothing factor in (0, 1]; 1.0 selects the raw window rate.
    double ewma_alpha = 0.5;

    // Extra warm replicas added on top of the predicted cold-start demand.
    int warm_redundancy = 1;

    // Enable arrival-rate driven proactive pre-warming.
    bool enable_warm_prediction = true;

    void validate() const {
        if (soft_concurrency < 1) {
            throw std::invalid_argument("soft_concurrency must be >= 1");
        }
        if (hard_concurrency < soft_concurrency) {
            throw std::invalid_argument("hard_concurrency must be >= soft_concurrency");
        }
        if (max_instances < 1) {
            throw std::invalid_argument("max_instances must be >= 1");
        }
        if (min_warm_instances < 0 || min_warm_instances > max_instances) {
            throw std::invalid_argument("min_warm_instances out of range");
        }
        if (queue_capacity < 0) {
            throw std::invalid_argument("queue_capacity must be >= 0");
        }
        if (queue_wait_timeout <= 0) {
            throw std::invalid_argument("queue_wait_timeout must be > 0");
        }
        if (cold_start_duration < 0) {
            throw std::invalid_argument("cold_start_duration must be >= 0");
        }
        if (idle_grace_period < 0) {
            throw std::invalid_argument("idle_grace_period must be >= 0");
        }
        if (rate_window <= 0) {
            throw std::invalid_argument("rate_window must be > 0");
        }
        if (ewma_alpha <= 0.0 || ewma_alpha > 1.0) {
            throw std::invalid_argument("ewma_alpha must be in (0, 1]");
        }
        if (warm_redundancy < 0) {
            throw std::invalid_argument("warm_redundancy must be >= 0");
        }
    }
};

} // namespace fgw
