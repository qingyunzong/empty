#pragma once

#include "erps/state_machine.hpp"

#include <cstddef>
#include <cstdint>
#include <vector>

namespace erps {

struct RingSimConfig {
    std::uint64_t latency_ms = 1;
    std::uint32_t max_hops = 64;
    bool forward_raps = true;
};

struct RingSimStats {
    std::uint64_t raps_generated = 0;
    std::uint64_t raps_delivered = 0;
    std::uint64_t dropped_link_down = 0;
    std::uint64_t dropped_hop_limit = 0;
    std::uint64_t dropped_duplicate = 0;
    std::uint64_t dropped_self = 0;
};

struct StateTransition {
    std::uint64_t at_ms = 0;
    std::size_t node = 0;
    State from = State::Idle;
    State to = State::Idle;
};

class RingSimulation {
public:
    RingSimulation(std::vector<NodeConfig> nodes, RingSimConfig sim_config = {});

    std::size_t size() const noexcept { return engines_.size(); }
    std::size_t linkCount() const noexcept { return links_up_.size(); }

    Engine& engine(std::size_t index) noexcept { return engines_[index]; }
    const Engine& engine(std::size_t index) const noexcept { return engines_[index]; }

    const RingSimConfig& config() const noexcept { return config_; }
    const RingSimStats& stats() const noexcept { return stats_; }
    std::uint64_t now() const noexcept { return now_; }

    std::uint32_t fdbFlushCount(std::size_t node) const noexcept {
        return fdb_flushes_[node];
    }
    std::uint32_t totalFdbFlushes() const noexcept;

    bool linkUp(std::size_t link) const noexcept { return links_up_[link]; }
    void failLink(std::size_t link);
    void restoreLink(std::size_t link);
    void command(std::size_t node, Command command, Port port);
    void command(std::size_t node, Command command);

    void start();
    void runUntil(std::uint64_t time_ms);
    void runFor(std::uint64_t duration_ms);

    // Data-plane topology checks.  A link carries traffic only when it is up
    // and neither endpoint ring port is blocked.
    bool dataLinkActive(std::size_t link) const noexcept;
    std::size_t activeDataLinkCount() const noexcept;
    bool hasDataLoop() const noexcept;
    bool allNodesConnected() const noexcept;
    std::size_t reachableNodeCount(std::size_t start) const noexcept;
    // A broadcast injected at "start" storms exactly when the forwarding
    // graph contains a cycle.
    bool broadcastWouldStorm(std::size_t start) const noexcept;

    const std::vector<StateTransition>& transitions() const noexcept {
        return transitions_;
    }

private:
    struct Message {
        std::uint64_t deliver_at = 0;
        std::uint64_t sequence = 0;
        std::uint64_t origin = 0;
        std::size_t source_node = 0;
        std::uint32_t hop = 0;
        Port tx_port = Port::West;
        RapsPdu pdu{};
    };

    void applyActions(std::size_t node, const Actions& actions);
    void emit(std::size_t node, Port port, const RapsPdu& pdu, std::uint64_t origin,
              std::uint32_t hop);
    void enqueue(const Message& message);
    void deliverDue();
    void deliver(const Message& message);
    bool seenOrigin(std::size_t node, std::uint64_t origin);

    RingSimConfig config_{};
    std::vector<Engine> engines_;
    std::vector<bool> links_up_;
    std::vector<std::uint32_t> fdb_flushes_;
    std::vector<State> last_states_;
    std::vector<std::vector<std::uint64_t>> seen_origins_;
    std::vector<Message> queue_;
    std::vector<StateTransition> transitions_;
    RingSimStats stats_{};
    std::uint64_t now_ = 0;
    std::uint64_t next_sequence_ = 0;
    std::uint64_t next_origin_ = 0;
    bool started_ = false;
};

}  // namespace erps
