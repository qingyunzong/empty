#include "erps/ring_sim.hpp"

#include <algorithm>

namespace erps {
namespace {

std::size_t neighbourEast(std::size_t node, std::size_t count) noexcept {
    return (node + 1) % count;
}

std::size_t neighbourWest(std::size_t node, std::size_t count) noexcept {
    return (node + count - 1) % count;
}

std::size_t linkForPort(std::size_t node, Port port, std::size_t count) noexcept {
    return port == Port::East ? node : neighbourWest(node, count);
}

Port receivePortFor(Port tx_port) noexcept {
    return tx_port == Port::East ? Port::West : Port::East;
}

Port oppositePort(Port port) noexcept {
    return port == Port::West ? Port::East : Port::West;
}

struct DisjointSet {
    std::vector<std::size_t> parent;
    std::vector<std::size_t> rank;

    explicit DisjointSet(std::size_t count) : parent(count), rank(count, 0) {
        for (std::size_t i = 0; i < count; ++i) {
            parent[i] = i;
        }
    }

    std::size_t find(std::size_t value) {
        std::size_t root = value;
        while (parent[root] != root) {
            root = parent[root];
        }
        while (parent[value] != value) {
            std::size_t next = parent[value];
            parent[value] = root;
            value = next;
        }
        return root;
    }

    bool unite(std::size_t a, std::size_t b) {
        a = find(a);
        b = find(b);
        if (a == b) {
            return false;
        }
        if (rank[a] < rank[b]) {
            std::swap(a, b);
        }
        parent[b] = a;
        if (rank[a] == rank[b]) {
            ++rank[a];
        }
        return true;
    }
};

}  // namespace

RingSimulation::RingSimulation(
    std::vector<NodeConfig> nodes, RingSimConfig sim_config)
    : config_(sim_config) {
    if (config_.latency_ms == 0) {
        config_.latency_ms = 1;
    }
    engines_.reserve(nodes.size());
    for (const NodeConfig& node : nodes) {
        engines_.emplace_back(node, 0);
    }
    links_up_.assign(nodes.size(), true);
    fdb_flushes_.assign(nodes.size(), 0);
    last_states_.assign(nodes.size(), State::Idle);
    seen_origins_.resize(nodes.size());
}

std::uint32_t RingSimulation::totalFdbFlushes() const noexcept {
    std::uint32_t total = 0;
    for (std::uint32_t count : fdb_flushes_) {
        total += count;
    }
    return total;
}

void RingSimulation::enqueue(const Message& message) {
    queue_.push_back(message);
    std::sort(queue_.begin(), queue_.end(),
              [](const Message& a, const Message& b) {
                  if (a.deliver_at != b.deliver_at) {
                      return a.deliver_at < b.deliver_at;
                  }
                  return a.sequence < b.sequence;
              });
}

void RingSimulation::emit(
    std::size_t node, Port port, const RapsPdu& pdu, std::uint64_t origin,
    std::uint32_t hop) {
    if (engines_.size() < 2) {
        return;
    }
    const std::size_t link = linkForPort(node, port, engines_.size());
    if (!links_up_[link]) {
        ++stats_.dropped_link_down;
        return;
    }

    Message message{};
    message.deliver_at = now_ + config_.latency_ms;
    message.sequence = next_sequence_++;
    message.origin = origin;
    message.source_node = node;
    message.hop = hop;
    message.tx_port = port;
    message.pdu = pdu;
    enqueue(message);
}

void RingSimulation::applyActions(std::size_t node, const Actions& actions) {
    for (std::size_t i = 0; i < actions.count; ++i) {
        const Action& action = actions[i];
        switch (action.kind) {
            case ActionKind::StateChange: {
                const StateTransition transition{
                    now_, node, last_states_[node], action.state};
                if (transition.from != transition.to) {
                    transitions_.push_back(transition);
                    last_states_[node] = transition.to;
                }
                break;
            }
            case ActionKind::FlushFdb:
                ++fdb_flushes_[node];
                break;
            case ActionKind::Transmit: {
                ++stats_.raps_generated;
                const std::uint64_t origin = next_origin_++;
                emit(node, action.port, action.pdu, origin, 1);
                break;
            }
            case ActionKind::BlockPort:
            case ActionKind::UnblockPort:
                break;
        }
    }
}

void RingSimulation::start() {
    if (started_) {
        return;
    }
    started_ = true;
    for (std::size_t i = 0; i < engines_.size(); ++i) {
        applyActions(i, engines_[i].start(now_));
    }
}

bool RingSimulation::seenOrigin(std::size_t node, std::uint64_t origin) {
    auto& seen = seen_origins_[node];
    if (std::find(seen.begin(), seen.end(), origin) != seen.end()) {
        return true;
    }
    seen.push_back(origin);
    if (seen.size() > 128) {
        seen.erase(seen.begin(), seen.begin() + 32);
    }
    return false;
}

void RingSimulation::deliver(const Message& message) {
    const std::size_t count = engines_.size();
    const std::size_t destination = message.tx_port == Port::East
                                        ? neighbourEast(message.source_node, count)
                                        : neighbourWest(message.source_node, count);
    const Port rx_port = receivePortFor(message.tx_port);
    const std::size_t link =
        linkForPort(message.source_node, message.tx_port, count);
    if (!links_up_[link]) {
        ++stats_.dropped_link_down;
        return;
    }

    if (message.pdu.node_id == engines_[destination].config().node_id) {
        ++stats_.dropped_self;
        return;
    }
    if (seenOrigin(destination, message.origin)) {
        ++stats_.dropped_duplicate;
        return;
    }

    ++stats_.raps_delivered;
    Engine& destination_engine = engines_[destination];
    applyActions(destination, destination_engine.onRaps(message.pdu, rx_port, now_));

    if (!config_.forward_raps || message.hop >= config_.max_hops) {
        if (message.hop >= config_.max_hops) {
            ++stats_.dropped_hop_limit;
        }
        return;
    }

    // Transparently bridge the R-APS PDU around the ring, but only when the
    // ingress and egress ports are not blocked for the R-APS channel.
    if (destination_engine.isPortBlocked(rx_port)) {
        return;
    }
    const Port egress = oppositePort(rx_port);
    if (destination_engine.isPortBlocked(egress)) {
        return;
    }
    emit(destination, egress, message.pdu, message.origin, message.hop + 1);
}

void RingSimulation::deliverDue() {
    std::size_t delivered = 0;
    while (delivered < queue_.size() && queue_[delivered].deliver_at <= now_) {
        const Message message = queue_[delivered];
        ++delivered;
        deliver(message);
    }
    if (delivered != 0) {
        queue_.erase(queue_.begin(), queue_.begin() + static_cast<std::ptrdiff_t>(delivered));
    }
}

void RingSimulation::runUntil(std::uint64_t time_ms) {
    start();
    while (now_ <= time_ms) {
        deliverDue();
        for (std::size_t i = 0; i < engines_.size(); ++i) {
            applyActions(i, engines_[i].onTick(now_));
        }
        ++now_;
    }
}

void RingSimulation::runFor(std::uint64_t duration_ms) {
    runUntil(now_ + duration_ms);
}

void RingSimulation::failLink(std::size_t link) {
    if (link >= links_up_.size() || !links_up_[link]) {
        return;
        }
    links_up_[link] = false;
    const std::size_t count = engines_.size();
    applyActions(link, engines_[link].onLocalFailure(Port::East, now_));
    const std::size_t west_node = neighbourEast(link, count);
    applyActions(west_node, engines_[west_node].onLocalFailure(Port::West, now_));
}

void RingSimulation::restoreLink(std::size_t link) {
    if (link >= links_up_.size() || links_up_[link]) {
        return;
    }
    links_up_[link] = true;
    const std::size_t count = engines_.size();
    applyActions(link, engines_[link].onLocalFailureClear(Port::East, now_));
    const std::size_t west_node = neighbourEast(link, count);
    applyActions(west_node, engines_[west_node].onLocalFailureClear(Port::West, now_));
}

void RingSimulation::command(std::size_t node, Command command, Port port) {
    if (node >= engines_.size()) {
        return;
    }
    applyActions(node, engines_[node].onCommand(command, port, now_));
}

void RingSimulation::command(std::size_t node, Command command) {
    if (node >= engines_.size()) {
        return;
    }
    applyActions(node, engines_[node].onCommand(command, now_));
}

bool RingSimulation::dataLinkActive(std::size_t link) const noexcept {
    if (link >= links_up_.size() || !links_up_[link]) {
        return false;
    }
    const std::size_t count = engines_.size();
    const std::size_t east_node = link;
    const std::size_t west_node = neighbourEast(link, count);
    return !engines_[east_node].isPortBlocked(Port::East) &&
           !engines_[west_node].isPortBlocked(Port::West);
}

std::size_t RingSimulation::activeDataLinkCount() const noexcept {
    std::size_t active = 0;
    for (std::size_t i = 0; i < links_up_.size(); ++i) {
        if (dataLinkActive(i)) {
            ++active;
        }
    }
    return active;
}

bool RingSimulation::hasDataLoop() const noexcept {
    const std::size_t count = engines_.size();
    DisjointSet sets(count);
    for (std::size_t i = 0; i < links_up_.size(); ++i) {
        if (!dataLinkActive(i)) {
            continue;
        }
        if (!sets.unite(i, neighbourEast(i, count))) {
            return true;
        }
    }
    return false;
}

bool RingSimulation::allNodesConnected() const noexcept {
    const std::size_t count = engines_.size();
    if (count == 0) {
        return true;
    }
    DisjointSet sets(count);
    for (std::size_t i = 0; i < links_up_.size(); ++i) {
        if (dataLinkActive(i)) {
            sets.unite(i, neighbourEast(i, count));
        }
    }
    const std::size_t root = sets.find(0);
    for (std::size_t i = 1; i < count; ++i) {
        if (sets.find(i) != root) {
            return false;
        }
    }
    return true;
}

std::size_t RingSimulation::reachableNodeCount(std::size_t start) const noexcept {
    if (start >= engines_.size()) {
        return 0;
    }
    const std::size_t count = engines_.size();
    std::vector<bool> visited(count, false);
    std::vector<std::size_t> stack;
    stack.push_back(start);
    visited[start] = true;
    std::size_t reached = 0;
    while (!stack.empty()) {
        const std::size_t node = stack.back();
        stack.pop_back();
        ++reached;
        const std::size_t west_link = neighbourWest(node, count);
        const std::size_t east_link = node;
        const std::size_t west_node = west_link;
        const std::size_t east_node = neighbourEast(node, count);
        if (dataLinkActive(west_link) && !visited[west_node]) {
            visited[west_node] = true;
            stack.push_back(west_node);
        }
        if (dataLinkActive(east_link) && !visited[east_node]) {
            visited[east_node] = true;
            stack.push_back(east_node);
        }
    }
    return reached;
}

bool RingSimulation::broadcastWouldStorm(std::size_t start) const noexcept {
    if (start >= engines_.size()) {
        return false;
    }
    return hasDataLoop();
}

}  // namespace erps
