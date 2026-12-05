#pragma once

#include <algorithm>
#include <cstddef>
#include <limits>
#include <queue>
#include <stdexcept>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

namespace topo_comm {

enum class NodeType { GPU, NVSWITCH, PCIE_SWITCH, CPU_NUMA, NIC };
enum class LinkType { NVL, PIX, PXB, PHB, SYS, NET };

struct Node {
    size_t id = 0;
    NodeType type = NodeType::GPU;
    std::string name;
    size_t hostId = 0;
};

struct Link {
    size_t id = 0;
    size_t a = 0;
    size_t b = 0;
    double bandwidthGbps = 0.0;
    double latencyUs = 0.0;
    LinkType type = LinkType::PIX;
    bool enabled = true;
};

struct PathOptions {
    std::vector<LinkType> forbiddenTypes;
    const std::vector<double>* residualCapacity = nullptr;
};

struct PathResult {
    bool reachable = false;
    std::vector<size_t> nodePath;
    std::vector<size_t> linkIds;
    double bottleneckGbps = 0.0;
    double latencyUs = 0.0;
    size_t hops = 0;
    size_t sysLinkCount = 0;
    size_t nonNvLinkCount = 0;
};

struct NicAffinity {
    size_t gpuId = 0;
    size_t nicId = 0;
    PathResult path;
};

inline std::string toString(NodeType type) {
    switch (type) {
    case NodeType::GPU: return "GPU";
    case NodeType::NVSWITCH: return "NVSWITCH";
    case NodeType::PCIE_SWITCH: return "PCIE_SWITCH";
    case NodeType::CPU_NUMA: return "CPU_NUMA";
    case NodeType::NIC: return "NIC";
    }
    return "UNKNOWN";
}

inline std::string toString(LinkType type) {
    switch (type) {
    case LinkType::NVL: return "NVL";
    case LinkType::PIX: return "PIX";
    case LinkType::PXB: return "PXB";
    case LinkType::PHB: return "PHB";
    case LinkType::SYS: return "SYS";
    case LinkType::NET: return "NET";
    }
    return "UNKNOWN";
}

class Topology {
public:
    size_t addNode(NodeType type, std::string name, size_t hostId = 0) {
        Node node;
        node.id = nodes_.size();
        node.type = type;
        node.name = std::move(name);
        node.hostId = hostId;
        nodes_.push_back(node);
        adjacency_.emplace_back();
        return node.id;
    }

    size_t addLink(size_t a, size_t b, double bandwidthGbps,
                   double latencyUs, LinkType type) {
        if (a == b)
            throw std::invalid_argument("self links are not supported");
        if (a >= nodes_.size() || b >= nodes_.size())
            throw std::invalid_argument("link endpoint does not exist");
        if (!(bandwidthGbps > 0.0))
            throw std::invalid_argument("link bandwidth must be positive");
        if (latencyUs < 0.0)
            throw std::invalid_argument("link latency cannot be negative");

        Link link;
        link.id = links_.size();
        link.a = a;
        link.b = b;
        link.bandwidthGbps = bandwidthGbps;
        link.latencyUs = latencyUs;
        link.type = type;
        links_.push_back(link);
        adjacency_[a].push_back(link.id);
        adjacency_[b].push_back(link.id);
        return link.id;
    }

    void setLinkEnabled(size_t linkId, bool enabled) {
        if (linkId >= links_.size())
            throw std::invalid_argument("link id is out of range");
        links_[linkId].enabled = enabled;
    }

    const Node& node(size_t id) const {
        checkNode(id);
        return nodes_[id];
    }

    const Link& link(size_t id) const {
        if (id >= links_.size())
            throw std::invalid_argument("link id is out of range");
        return links_[id];
    }

    const std::vector<Node>& nodes() const { return nodes_; }
    const std::vector<Link>& links() const { return links_; }

    std::vector<size_t> nodesOfType(NodeType type, size_t hostId = 0) const {
        std::vector<size_t> result;
        for (const Node& node : nodes_) {
            if (node.type == type && node.hostId == hostId)
                result.push_back(node.id);
        }
        return result;
    }

    std::vector<size_t> allNodesOfType(NodeType type) const {
        std::vector<size_t> result;
        for (const Node& node : nodes_) {
            if (node.type == type)
                result.push_back(node.id);
        }
        return result;
    }

    std::vector<size_t> gpus(size_t hostId = 0) const {
        return nodesOfType(NodeType::GPU, hostId);
    }

    std::vector<size_t> allGpus() const {
        return allNodesOfType(NodeType::GPU);
    }

    std::vector<size_t> nics(size_t hostId = 0) const {
        return nodesOfType(NodeType::NIC, hostId);
    }

    std::vector<size_t> allNics() const {
        return allNodesOfType(NodeType::NIC);
    }

    PathResult findPath(size_t source, size_t destination,
                        const PathOptions& options = {}) const {
        checkNode(source);
        checkNode(destination);
        if (options.residualCapacity != nullptr &&
            options.residualCapacity->size() != links_.size()) {
            throw std::invalid_argument("residual capacity size mismatch");
        }

        struct Label {
            bool reachable = false;
            double bandwidth = 0.0;
            size_t hops = 0;
            double latency = 0.0;
            size_t sysCount = 0;
            size_t nonNvCount = 0;
            size_t previousNode = 0;
            size_t previousLink = 0;
        };

        std::vector<Label> labels(nodes_.size());
        using QueueItem =
            std::tuple<double, size_t, double, size_t, size_t, size_t>;
        std::priority_queue<QueueItem, std::vector<QueueItem>,
                            std::greater<QueueItem>> queue;
        labels[source].reachable = true;
        labels[source].bandwidth = std::numeric_limits<double>::infinity();
        queue.emplace(0.0, 0, 0.0, 0, 0, source);

        while (!queue.empty()) {
            auto item = queue.top();
            queue.pop();
            size_t hops = static_cast<size_t>(std::get<1>(item));
            double latency = std::get<2>(item);
            size_t sysCount = std::get<3>(item);
            size_t nonNvCount = std::get<4>(item);
            size_t current = std::get<5>(item);
            const Label& currentLabel = labels[current];
            if (hops != currentLabel.hops ||
                latency != currentLabel.latency ||
                sysCount != currentLabel.sysCount ||
                nonNvCount != currentLabel.nonNvCount) {
                continue;
            }

            for (size_t linkId : adjacency_[current]) {
                const Link& edge = links_[linkId];
                if (!edge.enabled || isForbidden(edge.type, options))
                    continue;
                double capacity = edge.bandwidthGbps;
                if (options.residualCapacity != nullptr) {
                    capacity = std::min(
                        capacity, (*options.residualCapacity)[linkId]);
                }
                if (!(capacity > 0.0))
                    continue;

                size_t next = edge.a == current ? edge.b : edge.a;
                double nextBandwidth =
                    std::min(currentLabel.bandwidth, capacity);
                size_t nextHops = currentLabel.hops + 1;
                double nextLatency = currentLabel.latency + edge.latencyUs;
                size_t nextSys =
                    currentLabel.sysCount + (edge.type == LinkType::SYS);
                size_t nextNonNv =
                    currentLabel.nonNvCount +
                    (edge.type == LinkType::NVL ? 0U : 1U);
                Label& target = labels[next];

                bool better = !target.reachable;
                if (!better) {
                    better = nextBandwidth > target.bandwidth;
                    if (!better && nextBandwidth == target.bandwidth) {
                        better = nextHops < target.hops;
                        if (!better && nextHops == target.hops) {
                            better = nextLatency < target.latency;
                            if (!better && nextLatency == target.latency) {
                                better = nextSys < target.sysCount;
                                if (!better && nextSys == target.sysCount)
                                    better = nextNonNv < target.nonNvCount;
                            }
                        }
                    }
                }

                if (better) {
                    target = {true, nextBandwidth, nextHops, nextLatency,
                              nextSys, nextNonNv, current, linkId};
                    queue.emplace(-nextBandwidth, nextHops, nextLatency,
                                  nextSys, nextNonNv, next);
                }
            }
        }

        PathResult result;
        result.reachable = labels[destination].reachable;
        if (!result.reachable)
            return result;

        std::vector<size_t> reverseNodes;
        size_t current = destination;
        while (current != source) {
            reverseNodes.push_back(current);
            result.linkIds.push_back(labels[current].previousLink);
            current = labels[current].previousNode;
        }
        reverseNodes.push_back(source);
        result.nodePath.assign(reverseNodes.rbegin(), reverseNodes.rend());
        std::reverse(result.linkIds.begin(), result.linkIds.end());
        result.bottleneckGbps = labels[destination].bandwidth;
        result.latencyUs = labels[destination].latency;
        result.hops = labels[destination].hops;
        result.sysLinkCount = labels[destination].sysCount;
        result.nonNvLinkCount = labels[destination].nonNvCount;
        return result;
    }

    std::vector<NicAffinity> assignNicAffinities(size_t hostId = 0) const;

private:
    void checkNode(size_t id) const {
        if (id >= nodes_.size())
            throw std::invalid_argument("node id is out of range");
    }

    static bool isForbidden(LinkType type, const PathOptions& options) {
        return std::find(options.forbiddenTypes.begin(),
                         options.forbiddenTypes.end(), type) !=
               options.forbiddenTypes.end();
    }

    std::vector<Node> nodes_;
    std::vector<Link> links_;
    std::vector<std::vector<size_t>> adjacency_;
};

inline std::vector<NicAffinity>
Topology::assignNicAffinities(size_t hostId) const {
    std::vector<size_t> gpuIds = gpus(hostId);
    std::vector<size_t> nicIds = nics(hostId);
    if (gpuIds.empty() || nicIds.empty())
        return {};

    struct Candidate {
        size_t gpuIndex = 0;
        size_t nicIndex = 0;
        int cost = 0;
        PathResult path;
    };

    std::vector<std::vector<Candidate>> candidates(gpuIds.size());
    for (size_t gpuIndex = 0; gpuIndex < gpuIds.size(); ++gpuIndex) {
        for (size_t nicIndex = 0; nicIndex < nicIds.size(); ++nicIndex) {
            PathResult path = findPath(gpuIds[gpuIndex], nicIds[nicIndex]);
            if (path.reachable)
                candidates[gpuIndex].push_back(
                    {gpuIndex, nicIndex, 0, path});
        }
        if (candidates[gpuIndex].empty())
            throw std::runtime_error("GPU has no reachable NIC");

        std::sort(candidates[gpuIndex].begin(), candidates[gpuIndex].end(),
                  [](const Candidate& left, const Candidate& right) {
                      if (left.path.bottleneckGbps !=
                          right.path.bottleneckGbps)
                          return left.path.bottleneckGbps >
                                 right.path.bottleneckGbps;
                      if (left.path.hops != right.path.hops)
                          return left.path.hops < right.path.hops;
                      if (left.path.latencyUs != right.path.latencyUs)
                          return left.path.latencyUs < right.path.latencyUs;
                      return left.nicIndex < right.nicIndex;
                  });
        for (size_t rank = 0; rank < candidates[gpuIndex].size(); ++rank)
            candidates[gpuIndex][rank].cost =
                static_cast<int>(rank * 100000U);
    }

    size_t nicCapacity =
        (gpuIds.size() + nicIds.size() - 1) / nicIds.size();
    size_t source = 0;
    size_t gpuBase = 1;
    size_t nicBase = gpuBase + gpuIds.size();
    size_t sink = nicBase + nicIds.size();

    struct FlowEdge {
        size_t to = 0;
        size_t reverse = 0;
        size_t capacity = 0;
        int cost = 0;
        Candidate candidate;
    };
    std::vector<std::vector<FlowEdge>> graph(sink + 1);
    auto addFlowEdge = [&](size_t from, size_t to, size_t capacity, int cost,
                           Candidate candidate = {}) {
        FlowEdge forward{to, graph[to].size(), capacity, cost, candidate};
        FlowEdge reverse{from, graph[from].size(), 0, -cost, {}};
        graph[from].push_back(forward);
        graph[to].push_back(reverse);
    };

    for (size_t gpuIndex = 0; gpuIndex < gpuIds.size(); ++gpuIndex) {
        addFlowEdge(source, gpuBase + gpuIndex, 1, 0);
        for (const Candidate& candidate : candidates[gpuIndex])
            addFlowEdge(gpuBase + gpuIndex, nicBase + candidate.nicIndex, 1,
                        candidate.cost, candidate);
    }
    for (size_t nicIndex = 0; nicIndex < nicIds.size(); ++nicIndex)
        addFlowEdge(nicBase + nicIndex, sink, nicCapacity, 0);

    std::vector<NicAffinity> result(gpuIds.size());
    size_t assigned = 0;
    for (size_t iteration = 0; iteration < gpuIds.size(); ++iteration) {
        std::vector<long long> distance(
            sink + 1, std::numeric_limits<long long>::max());
        std::vector<size_t> parentNode(sink + 1, 0);
        std::vector<size_t> parentEdge(sink + 1, 0);
        std::vector<char> queued(sink + 1, false);
        std::queue<size_t> queue;
        distance[source] = 0;
        queue.push(source);
        queued[source] = true;

        while (!queue.empty()) {
            size_t current = queue.front();
            queue.pop();
            queued[current] = false;
            for (size_t edgeIndex = 0; edgeIndex < graph[current].size();
                 ++edgeIndex) {
                const FlowEdge& edge = graph[current][edgeIndex];
                if (edge.capacity == 0)
                    continue;
                long long nextDistance = distance[current] + edge.cost;
                if (nextDistance >= distance[edge.to])
                    continue;
                distance[edge.to] = nextDistance;
                parentNode[edge.to] = current;
                parentEdge[edge.to] = edgeIndex;
                if (!queued[edge.to]) {
                    queue.push(edge.to);
                    queued[edge.to] = true;
                }
            }
        }

        if (distance[sink] == std::numeric_limits<long long>::max())
            break;

        Candidate assignedCandidate;
        size_t current = sink;
        while (current != source) {
            size_t previous = parentNode[current];
            FlowEdge& edge = graph[previous][parentEdge[current]];
            if (previous >= gpuBase && previous < nicBase &&
                current >= nicBase && current < sink) {
                assignedCandidate = edge.candidate;
            }
            edge.capacity -= 1;
            graph[current][edge.reverse].capacity += 1;
            current = previous;
        }

        NicAffinity affinity;
        affinity.gpuId = gpuIds[assignedCandidate.gpuIndex];
        affinity.nicId = nicIds[assignedCandidate.nicIndex];
        affinity.path = assignedCandidate.path;
        result[assignedCandidate.gpuIndex] = affinity;
        ++assigned;
    }

    if (assigned != gpuIds.size())
        throw std::runtime_error("balanced NIC affinity assignment failed");
    return result;
}

} // namespace topo_comm
