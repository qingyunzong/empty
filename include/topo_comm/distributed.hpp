#pragma once

#include <algorithm>
#include <cstddef>
#include <limits>
#include <map>
#include <set>
#include <stdexcept>
#include <vector>

#include "planner.hpp"
#include "topology.hpp"

namespace topo_comm {

struct LocalRingSegment {
    size_t hostId = 0;
    size_t entryNicId = 0;
    size_t exitNicId = 0;
    size_t entryGpuId = 0;
    size_t exitGpuId = 0;
    std::vector<size_t> gpuOrder;
    std::vector<PathResult> localLegs;
    PathResult entryGpuToNic;
    PathResult nicToEntryGpu;
    PathResult exitGpuToNic;
};

struct CrossHostLink {
    size_t sourceHost = 0;
    size_t destinationHost = 0;
    size_t sourceNicId = 0;
    size_t destinationNicId = 0;
    PathResult path;
};

struct GlobalRingPlan {
    std::vector<LocalRingSegment> segments;
    std::vector<CrossHostLink> crossLinks;
    std::vector<size_t> gpuOrder;
    double bottleneckGbps = 0.0;
};

struct LocalTreeSegment {
    size_t hostId = 0;
    size_t rootGpuId = 0;
    size_t rootNicId = 0;
    PathResult rootToNic;
    size_t rootGpuIdB = 0;
    size_t rootNicIdB = 0;
    PathResult rootToNicB;
    BinaryTree treeA;
    BinaryTree treeB;
};

struct GlobalTreePlan {
    std::vector<LocalTreeSegment> segments;
    std::vector<CrossHostLink> crossLinksA;
    std::vector<CrossHostLink> crossLinksB;
    double bottleneckGbps = 0.0;
};

class DistributedPlanner {
public:
    explicit DistributedPlanner(const Topology& topology);

    GlobalRingPlan buildGlobalRing(
        const SearchOptions& options = {}) const;

    GlobalTreePlan buildGlobalDoubleTrees(
        const SearchOptions& options = {}) const;

private:
    std::vector<size_t> collectHosts() const;
    GlobalRingPlan singleHostRing(size_t hostId,
                                  const SearchOptions& options) const;
    std::vector<size_t> findHostCycle(const std::vector<size_t>& hosts) const;
    std::vector<size_t> findHostChain(const std::vector<size_t>& hosts) const;
    CrossHostLink bestNetLink(size_t sourceHost, size_t destinationHost,
                              const std::vector<char>& usedNic) const;
    CrossHostLink directNetLink(size_t sourceHost, size_t sourceNicId,
                                size_t destinationHost,
                                size_t destinationNicId) const;
    LocalRingSegment buildLocalSegment(size_t hostId, size_t entryNicId,
                                       size_t exitNicId,
                                       const SearchOptions& options) const;
    std::map<size_t, std::pair<size_t, size_t>> assignCycleNicPairs(
        const std::vector<size_t>& hostOrder) const;
    std::vector<size_t> gpusOrderedByPath(
        const std::vector<size_t>& gpus, size_t nicId) const;
    bool findHamiltonianPath(size_t start, size_t end,
                             const std::vector<size_t>& gpus,
                             const SearchOptions& options,
                             std::vector<size_t>& order,
                             std::vector<PathResult>& legs) const;
    static double bestBottleneckLocal(const LocalRingSegment& segment);
    size_t chooseRootNic(size_t hostId, size_t rootGpuId) const;
    void validateGlobalRing(const GlobalRingPlan& plan) const;
    void validateGlobalTree(const GlobalTreePlan& plan) const;

    const Topology& topology_;
};

inline DistributedPlanner::DistributedPlanner(const Topology& topology)
    : topology_(topology) {}

inline std::vector<size_t> DistributedPlanner::collectHosts() const {
    std::vector<size_t> hosts;
    for (const Node& node : topology_.nodes()) {
        if (node.type != NodeType::GPU)
            continue;
        if (std::find(hosts.begin(), hosts.end(), node.hostId) == hosts.end())
            hosts.push_back(node.hostId);
    }
    std::sort(hosts.begin(), hosts.end());
    if (hosts.empty())
        throw std::runtime_error("topology contains no GPU host");
    return hosts;
}

inline GlobalRingPlan DistributedPlanner::singleHostRing(
    size_t hostId, const SearchOptions& options) const {
    SearchOptions localOptions = options;
    localOptions.nchannels = 1;
    RingPlanner planner(topology_);
    RingPlan ring = planner.search(localOptions);
    const RingChannel& channel = ring.channels.front();
    LocalRingSegment segment;
    segment.hostId = hostId;
    segment.gpuOrder = channel.gpuOrder;
    segment.localLegs = channel.legs;
    segment.entryGpuId = segment.gpuOrder.front();
    segment.exitGpuId = segment.gpuOrder.back();

    GlobalRingPlan plan;
    plan.segments.push_back(segment);
    plan.gpuOrder = segment.gpuOrder;
    plan.bottleneckGbps = channel.bottleneckGbps;
    return plan;
}

inline std::vector<size_t> DistributedPlanner::findHostCycle(
    const std::vector<size_t>& hosts) const {
    std::vector<size_t> order = hosts;
    std::vector<size_t> best = order;
    double bestBottleneck = -1.0;
    do {
        double bottleneck = std::numeric_limits<double>::infinity();
        for (size_t index = 0; index < order.size(); ++index) {
            CrossHostLink link = bestNetLink(
                order[index], order[(index + 1) % order.size()], {});
            bottleneck = std::min(bottleneck, link.path.bottleneckGbps);
        }
        if (bottleneck > bestBottleneck) {
            bestBottleneck = bottleneck;
            best = order;
        }
    } while (std::next_permutation(order.begin(), order.end()));
    if (!(bestBottleneck > 0.0))
        throw std::runtime_error("host network is not connected");
    return best;
}

inline std::vector<size_t> DistributedPlanner::findHostChain(
    const std::vector<size_t>& hosts) const {
    std::vector<size_t> order = hosts;
    std::vector<size_t> best = order;
    double bestBottleneck = -1.0;
    do {
        double bottleneck = std::numeric_limits<double>::infinity();
        for (size_t index = 1; index < order.size(); ++index) {
            CrossHostLink link =
                bestNetLink(order[index - 1], order[index], {});
            bottleneck = std::min(bottleneck, link.path.bottleneckGbps);
        }
        if (bottleneck > bestBottleneck) {
            bestBottleneck = bottleneck;
            best = order;
        }
    } while (std::next_permutation(order.begin(), order.end()));
    if (!(bestBottleneck > 0.0))
        throw std::runtime_error("host network is not connected");
    return best;
}

inline CrossHostLink DistributedPlanner::bestNetLink(
    size_t sourceHost, size_t destinationHost,
    const std::vector<char>& usedNic) const {
    std::vector<size_t> sourceNics = topology_.nics(sourceHost);
    std::vector<size_t> destinationNics = topology_.nics(destinationHost);
    CrossHostLink best;
    bool hasBest = false;
    PathOptions options;
    options.forbiddenTypes = {LinkType::SYS};

    for (size_t sourceNic : sourceNics) {
        if (!usedNic.empty() && usedNic[sourceNic])
            continue;
        for (size_t destinationNic : destinationNics) {
            if (!usedNic.empty() && usedNic[destinationNic])
                continue;
            PathResult path = topology_.findPath(
                sourceNic, destinationNic, options);
            if (!path.reachable)
                continue;
            bool usesNet = false;
            for (size_t linkId : path.linkIds) {
                if (topology_.link(linkId).type == LinkType::NET)
                    usesNet = true;
            }
            if (!usesNet)
                continue;
            CrossHostLink candidate{sourceHost, destinationHost, sourceNic,
                                    destinationNic, path};
            if (!hasBest ||
                path.bottleneckGbps > best.path.bottleneckGbps ||
                (path.bottleneckGbps == best.path.bottleneckGbps &&
                 path.hops < best.path.hops)) {
                hasBest = true;
                best = candidate;
            }
        }
    }
    if (!hasBest)
        throw std::runtime_error("no cross-host NET path is available");
    return best;
}

inline CrossHostLink DistributedPlanner::directNetLink(
    size_t sourceHost, size_t sourceNicId, size_t destinationHost,
    size_t destinationNicId) const {
    if (topology_.node(sourceNicId).type != NodeType::NIC ||
        topology_.node(destinationNicId).type != NodeType::NIC ||
        topology_.node(sourceNicId).hostId != sourceHost ||
        topology_.node(destinationNicId).hostId != destinationHost) {
        throw std::runtime_error("cross-host link endpoints must be local NICs");
    }
    PathOptions options;
    options.forbiddenTypes = {LinkType::SYS};
    PathResult path =
        topology_.findPath(sourceNicId, destinationNicId, options);
    bool usesNet = false;
    for (size_t linkId : path.linkIds) {
        if (topology_.link(linkId).type == LinkType::NET)
            usesNet = true;
    }
    if (!path.reachable || !usesNet)
        throw std::runtime_error("selected NIC pair has no NET path");
    return {sourceHost, destinationHost, sourceNicId,
            destinationNicId, path};
}

inline std::map<size_t, std::pair<size_t, size_t>>
DistributedPlanner::assignCycleNicPairs(
    const std::vector<size_t>& hostOrder) const {
    if (hostOrder.empty())
        throw std::runtime_error("host cycle cannot be empty");
    std::vector<std::pair<size_t, size_t>> pairs(hostOrder.size());
    bool solved = false;

    auto netReachable = [&](size_t sourceHost, size_t sourceNic,
                            size_t destinationHost,
                            size_t destinationNic) {
        try {
            directNetLink(sourceHost, sourceNic, destinationHost,
                          destinationNic);
            return true;
        } catch (const std::runtime_error&) {
            return false;
        }
    };

    auto backtrack = [&](auto&& self, size_t position) -> void {
        if (solved)
            return;
        if (position == hostOrder.size()) {
            size_t first = 0;
            size_t last = hostOrder.size() - 1;
            solved = netReachable(
                hostOrder[last], pairs[last].second,
                hostOrder[first], pairs[first].first);
            return;
        }

        size_t hostId = hostOrder[position];
        std::vector<size_t> nics = topology_.nics(hostId);
        for (size_t entry : nics) {
            for (size_t exit : nics) {
                if (nics.size() > 1 && entry == exit)
                    continue;
                if (position > 0) {
                    size_t previous = position - 1;
                    if (!netReachable(hostOrder[previous],
                                      pairs[previous].second, hostId,
                                      entry))
                        continue;
                }
                pairs[position] = {entry, exit};
                self(self, position + 1);
                if (solved)
                    return;
            }
        }
    };

    backtrack(backtrack, 0);
    if (!solved)
        throw std::runtime_error("cannot assign distinct entry/exit NICs");

    std::map<size_t, std::pair<size_t, size_t>> byHost;
    for (size_t index = 0; index < hostOrder.size(); ++index)
        byHost[hostOrder[index]] = pairs[index];
    return byHost;
}

inline GlobalRingPlan DistributedPlanner::buildGlobalRing(
    const SearchOptions& options) const {
    std::vector<size_t> hosts = collectHosts();
    if (hosts.size() == 1)
        return singleHostRing(hosts.front(), options);

    std::vector<size_t> hostOrder = findHostCycle(hosts);
    std::vector<CrossHostLink> crossLinks;
    std::vector<LocalRingSegment> segments;
    std::vector<size_t> globalOrder;
    double bottleneck = std::numeric_limits<double>::infinity();
    std::map<size_t, std::pair<size_t, size_t>> hostNicPairs =
        assignCycleNicPairs(hostOrder);

    for (size_t position = 0; position < hostOrder.size(); ++position) {
        size_t hostId = hostOrder[position];
        size_t previousHost =
            hostOrder[(position + hostOrder.size() - 1) % hostOrder.size()];
        size_t nextHost = hostOrder[(position + 1) % hostOrder.size()];
        size_t entryNicId = hostNicPairs[hostId].first;
        size_t exitNicId = hostNicPairs[hostId].second;
        size_t previousExitNicId = hostNicPairs[previousHost].second;
        size_t nextEntryNicId = hostNicPairs[nextHost].first;

        CrossHostLink incoming = directNetLink(
            previousHost, previousExitNicId, hostId, entryNicId);
        CrossHostLink outgoing = directNetLink(
            hostId, exitNicId, nextHost, nextEntryNicId);
        crossLinks.push_back(outgoing);

        LocalRingSegment segment =
            buildLocalSegment(hostId, entryNicId, exitNicId, options);
        segments.push_back(segment);
        for (const PathResult& leg : segment.localLegs)
            bottleneck = std::min(bottleneck, leg.bottleneckGbps);
        bottleneck = std::min(bottleneck, incoming.path.bottleneckGbps);
        bottleneck = std::min(bottleneck, outgoing.path.bottleneckGbps);
        bottleneck =
            std::min(bottleneck, segment.entryGpuToNic.bottleneckGbps);
        bottleneck =
            std::min(bottleneck, segment.exitGpuToNic.bottleneckGbps);

        for (size_t gpu : segment.gpuOrder)
            globalOrder.push_back(gpu);
    }

    GlobalRingPlan plan;
    plan.segments = std::move(segments);
    plan.crossLinks = std::move(crossLinks);
    plan.gpuOrder = std::move(globalOrder);
    plan.bottleneckGbps = bottleneck;
    validateGlobalRing(plan);
    return plan;
}

inline std::vector<size_t> DistributedPlanner::gpusOrderedByPath(
    const std::vector<size_t>& gpus, size_t nicId) const {
    std::vector<std::pair<PathResult, size_t>> scored;
    for (size_t gpu : gpus)
        scored.emplace_back(topology_.findPath(nicId, gpu), gpu);
    std::sort(scored.begin(), scored.end(),
              [](const auto& left, const auto& right) {
                  if (left.first.bottleneckGbps !=
                      right.first.bottleneckGbps)
                      return left.first.bottleneckGbps >
                             right.first.bottleneckGbps;
                  if (left.first.hops != right.first.hops)
                      return left.first.hops < right.first.hops;
                  return left.second < right.second;
              });
    std::vector<size_t> result;
    for (const auto& item : scored)
        result.push_back(item.second);
    return result;
}

inline bool DistributedPlanner::findHamiltonianPath(
    size_t start, size_t end, const std::vector<size_t>& gpus,
    const SearchOptions& options, std::vector<size_t>& order,
    std::vector<PathResult>& legs) const {
    struct State {
        std::vector<size_t> order;
        std::vector<char> visited;
        std::vector<PathResult> legs;
        size_t states = 0;
    } state;
    state.visited.assign(topology_.nodes().size(), false);
    state.order.push_back(start);
    state.visited[start] = true;
    bool found = false;

    auto dfs = [&](auto&& self) -> void {
        if (found || state.states >= options.maxSearchStates)
            return;
        ++state.states;
        if (state.order.size() == gpus.size()) {
            if (state.order.back() == end) {
                order = state.order;
                legs = state.legs;
                found = true;
            }
            return;
        }

        struct Candidate {
            size_t gpu = 0;
            PathResult path;
        };
        std::vector<Candidate> candidates;
        for (size_t gpu : gpus) {
            if (state.visited[gpu])
                continue;
            if (state.order.size() + 1 == gpus.size() && gpu != end)
                continue;
            PathResult path =
                topology_.findPath(state.order.back(), gpu);
            if (path.reachable &&
                path.bottleneckGbps >= options.minBandwidthGbps)
                candidates.push_back({gpu, path});
        }
        std::sort(candidates.begin(), candidates.end(),
                  [](const Candidate& left, const Candidate& right) {
                      detail::RouteScore leftScore =
                          detail::scoreOf(left.path);
                      detail::RouteScore rightScore =
                          detail::scoreOf(right.path);
                      return detail::betterRoute(leftScore, rightScore);
                  });

        for (const Candidate& candidate : candidates) {
            state.order.push_back(candidate.gpu);
            state.visited[candidate.gpu] = true;
            state.legs.push_back(candidate.path);
            self(self);
            state.legs.pop_back();
            state.visited[candidate.gpu] = false;
            state.order.pop_back();
            if (found)
                return;
        }
    };
    dfs(dfs);
    return found;
}

inline LocalRingSegment DistributedPlanner::buildLocalSegment(
    size_t hostId, size_t entryNicId, size_t exitNicId,
    const SearchOptions& options) const {
    std::vector<size_t> gpus = topology_.gpus(hostId);
    std::vector<size_t> entryCandidates =
        gpusOrderedByPath(gpus, entryNicId);
    std::vector<size_t> exitCandidates =
        gpusOrderedByPath(gpus, exitNicId);

    LocalRingSegment best;
    bool hasBest = false;
    for (size_t entryGpu : entryCandidates) {
        for (size_t exitGpu : exitCandidates) {
            if (gpus.size() > 1 && entryGpu == exitGpu)
                continue;
            LocalRingSegment candidate;
            candidate.hostId = hostId;
            candidate.entryNicId = entryNicId;
            candidate.exitNicId = exitNicId;
            candidate.entryGpuId = entryGpu;
            candidate.exitGpuId = exitGpu;
            candidate.nicToEntryGpu =
                topology_.findPath(entryNicId, entryGpu);
            candidate.entryGpuToNic =
                topology_.findPath(entryGpu, entryNicId);
            candidate.exitGpuToNic =
                topology_.findPath(exitGpu, exitNicId);
            if (!candidate.nicToEntryGpu.reachable ||
                !candidate.exitGpuToNic.reachable ||
                candidate.nicToEntryGpu.bottleneckGbps <
                    options.minBandwidthGbps ||
                candidate.exitGpuToNic.bottleneckGbps <
                    options.minBandwidthGbps)
                continue;
            if (!findHamiltonianPath(entryGpu, exitGpu, gpus, options,
                                     candidate.gpuOrder,
                                     candidate.localLegs))
                continue;

            double score =
                std::min(candidate.nicToEntryGpu.bottleneckGbps,
                         candidate.exitGpuToNic.bottleneckGbps);
            for (const PathResult& leg : candidate.localLegs)
                score = std::min(score, leg.bottleneckGbps);
            if (!hasBest || score > bestBottleneckLocal(best)) {
                hasBest = true;
                best = candidate;
            }
        }
    }
    if (!hasBest)
        throw std::runtime_error("local GPU Hamiltonian path failed");
    return best;
}

inline double DistributedPlanner::bestBottleneckLocal(
    const LocalRingSegment& segment) {
    double score = std::min(segment.nicToEntryGpu.bottleneckGbps,
                            segment.exitGpuToNic.bottleneckGbps);
    for (const PathResult& leg : segment.localLegs)
        score = std::min(score, leg.bottleneckGbps);
    return score;
}

inline size_t DistributedPlanner::chooseRootNic(
    size_t hostId, size_t rootGpuId) const {
    size_t bestNic = 0;
    bool hasBest = false;
    PathResult bestPath;
    for (size_t nicId : topology_.nics(hostId)) {
        PathResult path = topology_.findPath(rootGpuId, nicId);
        if (!path.reachable)
            continue;
        if (!hasBest ||
            path.bottleneckGbps > bestPath.bottleneckGbps ||
            (path.bottleneckGbps == bestPath.bottleneckGbps &&
             path.hops < bestPath.hops)) {
            hasBest = true;
            bestNic = nicId;
            bestPath = path;
        }
    }
    if (!hasBest)
        throw std::runtime_error("root GPU has no reachable NIC");
    return bestNic;
}

inline GlobalTreePlan DistributedPlanner::buildGlobalDoubleTrees(
    const SearchOptions& options) const {
    std::vector<size_t> hosts = collectHosts();
    std::vector<LocalTreeSegment> segments;
    double bottleneck = std::numeric_limits<double>::infinity();

    for (size_t hostId : hosts) {
        SearchOptions localOptions = options;
        localOptions.nchannels = 1;
        TreePlanner localPlanner(topology_, topology_.gpus(hostId));
        TreePlan localPlan = localPlanner.search(localOptions);
        const DoubleTreeChannel& channel = localPlan.channels.front();

        LocalTreeSegment segment;
        segment.hostId = hostId;
        segment.treeA = channel.treeA;
        segment.treeB = channel.treeB;
        segment.rootGpuId = channel.treeA.rootGpu;
        segment.rootNicId = chooseRootNic(hostId, segment.rootGpuId);
        segment.rootToNic =
            topology_.findPath(segment.rootGpuId, segment.rootNicId);
        segment.rootGpuIdB = channel.treeB.rootGpu;
        segment.rootNicIdB =
            chooseRootNic(hostId, segment.rootGpuIdB);
        segment.rootToNicB =
            topology_.findPath(segment.rootGpuIdB, segment.rootNicIdB);
        segments.push_back(segment);
        bottleneck = std::min(bottleneck, channel.bottleneckGbps);
        bottleneck =
            std::min(bottleneck, segment.rootToNic.bottleneckGbps);
        bottleneck =
            std::min(bottleneck, segment.rootToNicB.bottleneckGbps);
    }

    std::vector<CrossHostLink> crossLinksA;
    std::vector<CrossHostLink> crossLinksB;
    if (hosts.size() > 1) {
        std::vector<size_t> hostChain = findHostChain(hosts);
        for (size_t index = 1; index < hostChain.size(); ++index) {
            CrossHostLink link =
                bestNetLink(hostChain[index - 1], hostChain[index], {});
            crossLinksA.push_back(link);
            crossLinksB.push_back(link);
            bottleneck = std::min(bottleneck, link.path.bottleneckGbps);
        }
    }

    GlobalTreePlan plan;
    plan.segments = std::move(segments);
    plan.crossLinksA = std::move(crossLinksA);
    plan.crossLinksB = std::move(crossLinksB);
    plan.bottleneckGbps = bottleneck;
    validateGlobalTree(plan);
    return plan;
}

inline void DistributedPlanner::validateGlobalRing(
    const GlobalRingPlan& plan) const {
    std::vector<size_t> gpus = topology_.allGpus();
    if (plan.gpuOrder.size() != gpus.size())
        throw std::runtime_error("global ring does not cover every GPU");
    std::vector<char> seen(topology_.nodes().size(), false);
    for (size_t gpu : plan.gpuOrder) {
        if (seen[gpu])
            throw std::runtime_error("global ring contains duplicate GPU");
        seen[gpu] = true;
    }
    for (size_t gpu : gpus)
        if (!seen[gpu])
            throw std::runtime_error("global ring misses GPU");
}

inline void DistributedPlanner::validateGlobalTree(
    const GlobalTreePlan& plan) const {
    std::vector<size_t> gpus = topology_.allGpus();
    std::set<std::pair<size_t, size_t>> seenA;
    std::set<std::pair<size_t, size_t>> seenB;
    size_t internalA = 0;
    size_t internalB = 0;

    for (const LocalTreeSegment& segment : plan.segments) {
        size_t localGpuCount =
            topology_.gpus(segment.hostId).size();
        if (segment.treeA.internalGpus.size() * 2 != localGpuCount ||
            segment.treeB.internalGpus.size() * 2 != localGpuCount) {
            throw std::runtime_error(
                "local double tree internal/leaf sets are unbalanced");
        }
        seenA.insert({segment.hostId, segment.treeA.rootGpu});
        seenB.insert({segment.hostId, segment.treeB.rootGpu});
        internalA += segment.treeA.internalGpus.size();
        internalB += segment.treeB.internalGpus.size();
        for (const TreeEdge& edge : segment.treeA.edges) {
            auto key = std::make_pair(segment.hostId, edge.childGpu);
            if (!seenA.insert(key).second)
                throw std::runtime_error("global tree contains a cycle");
        }
        for (const TreeEdge& edge : segment.treeB.edges) {
            auto key = std::make_pair(segment.hostId, edge.childGpu);
            if (!seenB.insert(key).second)
                throw std::runtime_error("global tree contains a cycle");
        }
    }

    if (internalA * 2 != gpus.size() || internalB * 2 != gpus.size())
        throw std::runtime_error("double tree internal/leaf sets are unbalanced");
    for (size_t gpu : gpus) {
        std::pair<size_t, size_t> key =
            {topology_.node(gpu).hostId, gpu};
        if (seenA.find(key) == seenA.end() ||
            seenB.find(key) == seenB.end())
            throw std::runtime_error("global double tree misses GPU");
    }
    if (plan.crossLinksA.size() + 1 != plan.segments.size() ||
        plan.crossLinksB.size() + 1 != plan.segments.size())
        throw std::runtime_error("cross-host tree must be one host chain");
}

} // namespace topo_comm
