#pragma once

#include "eigrp/dual.hpp"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>

namespace eigrp {

struct SimulationStats {
    std::uint64_t messages_delivered = 0;
    std::uint64_t messages_dropped = 0;
    std::uint64_t adjacency_resets = 0;
};

// A single-threaded, deterministic multi-router simulator.  Delivery order is
// (time, sequence number), so tests are reproducible across platforms.
class NetworkSimulator {
public:
    explicit NetworkSimulator(DualConfig config = {},
                              TimePoint propagation_delay = 1,
                              TimePoint start_time = 0);
    ~NetworkSimulator();

    NetworkSimulator(const NetworkSimulator&) = delete;
    NetworkSimulator& operator=(const NetworkSimulator&) = delete;
    NetworkSimulator(NetworkSimulator&&) noexcept;
    NetworkSimulator& operator=(NetworkSimulator&&) noexcept;

    RouterId add_router();
    bool add_router(RouterId id);
    bool has_router(RouterId id) const;
    DualRouter& router(RouterId id);
    const DualRouter& router(RouterId id) const;

    bool add_link(RouterId a, RouterId b, Metric metric = 1,
                  std::optional<TimePoint> delay = std::nullopt);
    bool set_link_metric(RouterId a, RouterId b, Metric metric);
    Metric link_metric(RouterId a, RouterId b) const;
    bool fail_link(RouterId a, RouterId b);
    bool restore_link(RouterId a, RouterId b);
    bool is_link_up(RouterId a, RouterId b) const;

    void originate(RouterId router_id, PrefixId prefix, Metric local_metric = 0);
    void withdraw(RouterId router_id, PrefixId prefix);

    // A silent router continues to run its own timers and state machine but
    // all of its outbound packets are discarded.
    void set_router_silent(RouterId id, bool silent);
    bool is_router_silent(RouterId id) const;

    // Process events until no packets or routing timers remain.
    void run_until_idle(std::size_t max_work_units = 1'000'000);
    void advance(TimePoint duration);
    void advance_to(TimePoint absolute_time);
    bool idle() const;

    VirtualClock& clock() noexcept;
    const VirtualClock& clock() const noexcept;
    std::size_t queued_messages() const;
    const SimulationStats& stats() const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace eigrp
