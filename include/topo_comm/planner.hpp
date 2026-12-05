#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <limits>
#include <map>
#include <stdexcept>
#include <vector>

#include "topology.hpp"

namespace topo_comm {

struct SearchOptions {
    size_t nchannels = 1;
    double minBandwidthGbps = 0.0;
    size_t maxSearchStates = 200000;
    bool reserveMinimumBandwidth = true;
};

struct EdgeAllocation {
    size_t linkId = 0;
    std::vector<size_t> channelIds;
    std::vector<size_t> occurrenceCount;
    double capacityGbps = 0.0;
    double allocatedGbps = 0.0;
};

struct RingChannel {
    size_t channelId = 0;
    std::vector<size_t> gpuOrder;
    std::vector<PathResult> legs;
    double bottleneckGbps = 0.0;
    double allocatedRateGbps = 0.0;
    size_t sysLinkCount = 0;
    size_t nonNvLinkCount = 0;
};

struct RingPlan {
    std::vector<RingChannel> channels;
    std::vector<EdgeAllocation> edgeAllocations;
    double aggregateBandwidthGbps = 0.0;
};

struct TreeEdge {
    size_t parentGpu = 0;
    size_t childGpu = 0;
    PathResult path;
};

struct BinaryTree {
    size_t rootGpu = 0;
    std::vector<TreeEdge> edges;
    std::vector<size_t> internalGpus;
    std::vector<size_t> leafGpus;
    double bottleneckGbps = 0.0;
    size_t sysLinkCount = 0;
};

struct DoubleTreeChannel {
    size_t channelId = 0;
    BinaryTree treeA;
    BinaryTree treeB;
    double bottleneckGbps = 0.0;
    double allocatedRateGbps = 0.0;
};

struct TreePlan {
    std::vector<DoubleTreeChannel> channels;
    std::vector<EdgeAllocation> edgeAllocations;
    double aggregateBandwidthGbps = 0.0;
};

namespace detail {

struct RouteScore {
    double bottleneck = 0.0;
    size_t sysCount = 0;
    size_t nonNvCount = 0;
    size_t hops = 0;
    double latency = 0.0;
};

inline RouteScore scoreOf(const PathResult& path) {
    return {path.bottleneckGbps, path.sysLinkCount, path.nonNvLinkCount,
            path.hops, path.latencyUs};
}

inline bool betterRoute(const RouteScore& left, const RouteScore& right) {
    if (left.bottleneck != right.bottleneck)
        return left.bottleneck > right.bottleneck;
    if (left.sysCount != right.sysCount)
        return left.sysCount < right.sysCount;
    if (left.nonNvCount != right.nonNvCount)
        return left.nonNvCount < right.nonNvCount;
    if (left.hops != right.hops)
        return left.hops < right.hops;
    return left.latency < right.latency;
}

inline bool nearlyEqual(double left, double right) {
    return std::fabs(left - right) <=
           1e-10 * std::max(1.0, std::max(left, right));
}

} // namespace detail

class RingPlanner {
public:
    explicit RingPlanner(const Topology& topology) : topology_(topology) {}

    RingPlan search(const SearchOptions& options) const {
        if (options.nchannels == 0)
            throw std::invalid_argument("nchannels must be positive");

        std::vector<double> residual(topology_.links().size());
        for (const Link& link : topology_.links())
            residual[link.id] = link.bandwidthGbps;

        std::vector<RingChannel> channels;
        std::vector<size_t> sharedPenalty(topology_.links().size(), 0);
        for (size_t channelId = 0; channelId < options.nchannels;
             ++channelId) {
            RingChannel channel =
                findRing(channelId, residual, sharedPenalty, options);
            channels.push_back(channel);
            std::vector<char> reserved(topology_.links().size(), false);
            for (const PathResult& leg : channel.legs) {
                for (size_t linkId : leg.linkIds)
                    ++sharedPenalty[linkId];
                if (options.reserveMinimumBandwidth) {
                    for (size_t linkId : leg.linkIds)
                        if (!reserved[linkId]) {
                        residual[linkId] -= options.minBandwidthGbps;
                            reserved[linkId] = true;
                        }
                }
            }
        }

        RingPlan plan;
        plan.channels = std::move(channels);
        plan.edgeAllocations =
            allocateFairly(plan.channels, topology_, options);
        for (RingChannel& channel : plan.channels)
            plan.aggregateBandwidthGbps += channel.allocatedRateGbps;
        return plan;
    }

private:
    struct SearchState {
        std::vector<size_t> order;
        std::vector<char> visited;
        std::vector<PathResult> legs;
        double bottleneck = std::numeric_limits<double>::infinity();
        size_t sysCount = 0;
        size_t nonNvCount = 0;
        size_t states = 0;
    };

    RingChannel findRing(size_t channelId, const std::vector<double>& residual,
                         const std::vector<size_t>& sharedPenalty,
                         const SearchOptions& options) const {
        std::vector<size_t> gpus = topology_.gpus();
        if (gpus.empty())
            throw std::runtime_error("topology contains no GPU");

        RingChannel best;
        detail::RouteScore bestScore;
        size_t bestShared = std::numeric_limits<size_t>::max();
        SearchState state;
        state.visited.assign(topology_.nodes().size(), false);
        state.order.push_back(gpus.front());
        state.visited[gpus.front()] = true;

        dfsRing(gpus.front(), gpus, residual, sharedPenalty, options, state,
                best, bestScore, bestShared);
        if (best.gpuOrder.empty())
            throw std::runtime_error("no Hamiltonian ring satisfies bandwidth");
        best.channelId = channelId;
        return best;
    }

    void dfsRing(size_t firstGpu, const std::vector<size_t>& gpus,
                 const std::vector<double>& residual,
                 const std::vector<size_t>& sharedPenalty,
                 const SearchOptions& options, SearchState& state,
                 RingChannel& best, detail::RouteScore& bestScore,
                 size_t& bestShared) const {
        if (state.states >= options.maxSearchStates)
            return;
        ++state.states;

        if (state.order.size() == gpus.size()) {
            PathResult closing =
                pathWithResidual(state.order.back(), firstGpu, residual);
            if (!closing.reachable ||
                closing.bottleneckGbps < options.minBandwidthGbps)
                return;

            RingChannel candidate;
            candidate.gpuOrder = state.order;
            candidate.legs = state.legs;
            candidate.legs.push_back(closing);
            candidate.bottleneckGbps =
                std::min(state.bottleneck, closing.bottleneckGbps);
            candidate.sysLinkCount =
                state.sysCount + closing.sysLinkCount;
            candidate.nonNvLinkCount =
                state.nonNvCount + closing.nonNvLinkCount;
            size_t shared = 0;
            for (const PathResult& leg : candidate.legs)
                for (size_t linkId : leg.linkIds)
                    shared += sharedPenalty[linkId];

            detail::RouteScore candidateScore{
                candidate.bottleneckGbps, candidate.sysLinkCount,
                candidate.nonNvLinkCount, candidate.legs.size(), 0.0};
            for (const PathResult& leg : candidate.legs)
                candidateScore.latency += leg.latencyUs;

            if (candidate.gpuOrder.empty() ||
                detail::betterRoute(candidateScore, bestScore) ||
                (!detail::betterRoute(bestScore, candidateScore) &&
                 shared < bestShared)) {
                best = std::move(candidate);
                bestScore = candidateScore;
                bestShared = shared;
            }
            return;
        }

        struct Candidate {
            size_t gpu = 0;
            PathResult path;
            detail::RouteScore score;
        };
        std::vector<Candidate> candidates;
        for (size_t gpu : gpus) {
            if (state.visited[gpu])
                continue;
            PathResult path =
                pathWithResidual(state.order.back(), gpu, residual);
            if (!path.reachable ||
                path.bottleneckGbps < options.minBandwidthGbps)
                continue;
            candidates.push_back({gpu, path, detail::scoreOf(path)});
        }

        std::sort(candidates.begin(), candidates.end(),
                  [](const Candidate& left, const Candidate& right) {
                      return detail::betterRoute(left.score, right.score);
                  });
        if (candidates.empty())
            return;
        double upperBound = std::min(
            state.bottleneck,
            std::max_element(candidates.begin(), candidates.end(),
                             [](const Candidate& left,
                                const Candidate& right) {
                                 return left.path.bottleneckGbps <
                                        right.path.bottleneckGbps;
                             })->path.bottleneckGbps);
        if (!best.gpuOrder.empty() &&
            upperBound < best.bottleneckGbps) {
            return;
        }

        for (const Candidate& candidate : candidates) {
            state.order.push_back(candidate.gpu);
            state.visited[candidate.gpu] = true;
            state.legs.push_back(candidate.path);
            double previousBottleneck = state.bottleneck;
            size_t previousSys = state.sysCount;
            size_t previousNonNv = state.nonNvCount;
            state.bottleneck =
                std::min(state.bottleneck, candidate.path.bottleneckGbps);
            state.sysCount += candidate.path.sysLinkCount;
            state.nonNvCount += candidate.path.nonNvLinkCount;

            dfsRing(firstGpu, gpus, residual, sharedPenalty, options, state,
                    best, bestScore, bestShared);

            state.bottleneck = previousBottleneck;
            state.sysCount = previousSys;
            state.nonNvCount = previousNonNv;
            state.legs.pop_back();
            state.visited[candidate.gpu] = false;
            state.order.pop_back();
            if (state.states >= options.maxSearchStates)
                return;
        }
    }

    PathResult pathWithResidual(size_t source, size_t destination,
                                const std::vector<double>& residual) const {
        PathOptions options;
        options.residualCapacity = &residual;
        return topology_.findPath(source, destination, options);
    }

    static std::vector<EdgeAllocation>
    allocateFairly(const std::vector<RingChannel>& channels,
                   const Topology& topology, const SearchOptions& options) {
        std::map<size_t, EdgeAllocation> byLink;
        for (const RingChannel& channel : channels) {
            for (const PathResult& leg : channel.legs) {
                for (size_t linkId : leg.linkIds) {
                    EdgeAllocation& allocation = byLink[linkId];
                    if (allocation.channelIds.empty()) {
                        allocation.linkId = linkId;
                        allocation.capacityGbps =
                            topology.link(linkId).bandwidthGbps;
                    }
                    auto position = std::find(allocation.channelIds.begin(),
                                              allocation.channelIds.end(),
                                              channel.channelId);
                    if (position == allocation.channelIds.end()) {
                        allocation.channelIds.push_back(channel.channelId);
                        allocation.occurrenceCount.push_back(1);
                    } else {
                        (void)position;
                    }
                }
            }
        }

        std::vector<double> rates(channels.size(), 0.0);
        std::vector<char> active(channels.size(), true);
        size_t activeCount = channels.size();
        while (activeCount > 0) {
            double candidateRate = std::numeric_limits<double>::infinity();
            for (const auto& entry : byLink) {
                const EdgeAllocation& allocation = entry.second;
                double activeWeight = 0.0;
                double inactiveRate = 0.0;
                for (size_t index = 0; index < allocation.channelIds.size();
                     ++index) {
                    size_t channelId = allocation.channelIds[index];
                    double weight = static_cast<double>(
                        allocation.occurrenceCount[index]);
                    if (active[channelId]) {
                        activeWeight += weight;
                    } else {
                        inactiveRate += rates[channelId] * weight;
                    }
                }
                if (!(activeWeight > 0.0))
                    continue;
                double available =
                    allocation.capacityGbps - inactiveRate;
                candidateRate =
                    std::min(candidateRate, available / activeWeight);
            }

            std::vector<char> froze(channels.size(), false);
            for (const auto& entry : byLink) {
                const EdgeAllocation& allocation = entry.second;
                double activeWeight = 0.0;
                double inactiveRate = 0.0;
                for (size_t index = 0; index < allocation.channelIds.size();
                     ++index) {
                    size_t channelId = allocation.channelIds[index];
                    double weight = static_cast<double>(
                        allocation.occurrenceCount[index]);
                    if (active[channelId])
                        activeWeight += weight;
                    else
                        inactiveRate += rates[channelId] * weight;
                }
                if (!(activeWeight > 0.0))
                    continue;
                double linkRate =
                    (allocation.capacityGbps - inactiveRate) / activeWeight;
                if (detail::nearlyEqual(linkRate, candidateRate)) {
                    for (size_t channelId : allocation.channelIds) {
                        if (active[channelId])
                            froze[channelId] = true;
                    }
                }
            }

            for (size_t channelId = 0; channelId < channels.size();
                 ++channelId) {
                if (!froze[channelId])
                    continue;
                rates[channelId] = candidateRate;
                active[channelId] = false;
                --activeCount;
            }
        }

        for (RingChannel& channel : const_cast<std::vector<RingChannel>&>(
                 channels)) {
            channel.allocatedRateGbps = rates[channel.channelId];
            if (channel.allocatedRateGbps < options.minBandwidthGbps)
                throw std::runtime_error("channel rate below minimum");
        }

        std::vector<EdgeAllocation> result;
        for (auto& entry : byLink) {
            EdgeAllocation& allocation = entry.second;
            for (size_t index = 0; index < allocation.channelIds.size();
                 ++index) {
                allocation.allocatedGbps +=
                    rates[allocation.channelIds[index]] *
                    static_cast<double>(allocation.occurrenceCount[index]);
            }
            result.push_back(allocation);
        }
        return result;
    }

    const Topology& topology_;
};

class TreePlanner {
public:
    explicit TreePlanner(const Topology& topology,
                         std::vector<size_t> gpuScope = {})
        : topology_(topology), gpuScope_(std::move(gpuScope)) {}

    TreePlan search(const SearchOptions& options) const {
        if (options.nchannels == 0)
            throw std::invalid_argument("nchannels must be positive");

        std::vector<double> residual(topology_.links().size());
        for (const Link& link : topology_.links())
            residual[link.id] = link.bandwidthGbps;

        std::vector<DoubleTreeChannel> channels;
        for (size_t channelId = 0; channelId < options.nchannels;
             ++channelId) {
            std::vector<size_t> internalA = splitInternalGpus(channelId);
            std::vector<size_t> internalB;
            std::vector<char> inA(topology_.nodes().size(), false);
            for (size_t gpu : internalA)
                inA[gpu] = true;
            std::vector<size_t> scopedGpus =
                gpuScope_.empty() ? topology_.gpus() : gpuScope_;
            for (size_t gpu : scopedGpus)
                if (!inA[gpu])
                    internalB.push_back(gpu);

            DoubleTreeChannel channel;
            channel.channelId = channelId;
            channel.treeA = buildTree(internalA, residual, options);
            channel.treeB = buildTree(internalB, residual, options);
            channel.bottleneckGbps =
                std::min(channel.treeA.bottleneckGbps,
                         channel.treeB.bottleneckGbps);
            channels.push_back(channel);

            if (options.reserveMinimumBandwidth) {
                reserveTree(channel.treeA, residual,
                            options.minBandwidthGbps);
                reserveTree(channel.treeB, residual,
                            options.minBandwidthGbps);
            }
        }

        TreePlan plan;
        plan.channels = std::move(channels);
        plan.edgeAllocations = allocateFairly(plan.channels, topology_);
        for (DoubleTreeChannel& channel : plan.channels)
            plan.aggregateBandwidthGbps += channel.allocatedRateGbps;
        return plan;
    }

private:
    struct LeafCandidate {
        size_t leafIndex = 0;
        size_t parent = 0;
        int cost = 0;
        PathResult path;
    };

    std::vector<size_t> splitInternalGpus(size_t rotation) const {
        std::vector<size_t> gpus =
            gpuScope_.empty() ? topology_.gpus() : gpuScope_;
        if (gpus.size() < 4 || gpus.size() % 2 != 0)
            throw std::runtime_error("double binary tree requires even GPU count >= 4");

        std::vector<size_t> cpuNodes =
            topology_.nodesOfType(NodeType::CPU_NUMA);
        std::vector<std::pair<size_t, size_t>> ordered;
        for (size_t index = 0; index < gpus.size(); ++index) {
            size_t group = index % 2;
            if (!cpuNodes.empty()) {
                size_t bestCpu = 0;
                size_t bestHops = std::numeric_limits<size_t>::max();
                for (size_t cpuIndex = 0; cpuIndex < cpuNodes.size();
                     ++cpuIndex) {
                    PathResult path =
                        topology_.findPath(gpus[index], cpuNodes[cpuIndex]);
                    if (path.reachable && path.hops < bestHops) {
                        bestHops = path.hops;
                        bestCpu = cpuIndex;
                    }
                }
                group = bestCpu;
            }
            ordered.emplace_back(group, index);
        }
        std::sort(ordered.begin(), ordered.end());
        rotation %= gpus.size();
        std::rotate(ordered.begin(),
                    ordered.begin() + static_cast<long>(rotation),
                    ordered.end());

        std::vector<size_t> internal;
        for (size_t index = 0; index < ordered.size(); index += 2)
            internal.push_back(gpus[ordered[index].second]);
        return internal;
    }

    BinaryTree buildTree(const std::vector<size_t>& internalGpus,
                         const std::vector<double>& residual,
                         const SearchOptions& options) const {
        BinaryTree tree;
        tree.internalGpus = internalGpus;
        tree.rootGpu = internalGpus.front();
        tree.bottleneckGbps = std::numeric_limits<double>::infinity();

        std::vector<size_t> parentCandidates;
        std::vector<size_t> childCount(topology_.nodes().size(), 0);
        parentCandidates.push_back(tree.rootGpu);

        for (size_t index = 1; index < internalGpus.size(); ++index) {
            size_t child = internalGpus[index];
            TreeEdge bestEdge;
            bool hasBest = false;
            detail::RouteScore bestScore;
            for (size_t parent : parentCandidates) {
                size_t limit = parent == tree.rootGpu ? 1U : 2U;
                if (childCount[parent] >= limit)
                    continue;
                PathResult path =
                    pathWithResidual(parent, child, residual);
                if (!path.reachable ||
                    path.bottleneckGbps < options.minBandwidthGbps)
                    continue;
                detail::RouteScore score = detail::scoreOf(path);
                if (!hasBest || detail::betterRoute(score, bestScore)) {
                    hasBest = true;
                    bestScore = score;
                    bestEdge = {parent, child, path};
                }
            }
            if (!hasBest)
                throw std::runtime_error("internal binary tree construction failed");
            addEdge(tree, bestEdge, childCount);
            parentCandidates.push_back(child);
        }

        std::vector<char> isInternal(topology_.nodes().size(), false);
        for (size_t gpu : internalGpus)
            isInternal[gpu] = true;
        std::vector<size_t> leaves;
        std::vector<size_t> gpus =
            gpuScope_.empty() ? topology_.gpus() : gpuScope_;
        for (size_t gpu : gpus)
            if (!isInternal[gpu])
                leaves.push_back(gpu);
        tree.leafGpus = leaves;

        std::vector<std::vector<LeafCandidate>> candidates(leaves.size());
        for (size_t leafIndex = 0; leafIndex < leaves.size(); ++leafIndex) {
            for (size_t parent : internalGpus) {
                size_t limit = parent == tree.rootGpu ? 1U : 2U;
                if (childCount[parent] >= limit)
                    continue;
                PathResult path =
                    pathWithResidual(leaves[leafIndex], parent, residual);
                if (path.reachable &&
                    path.bottleneckGbps >= options.minBandwidthGbps)
                    candidates[leafIndex].push_back(
                        {leafIndex, parent, 0, path});
            }
            if (candidates[leafIndex].empty())
                throw std::runtime_error("leaf cannot attach to binary tree");
            std::sort(candidates[leafIndex].begin(),
                      candidates[leafIndex].end(),
                      [](const LeafCandidate& left,
                         const LeafCandidate& right) {
                          return detail::betterRoute(
                              detail::scoreOf(left.path),
                              detail::scoreOf(right.path));
                      });
            for (size_t rank = 0; rank < candidates[leafIndex].size();
                 ++rank)
                candidates[leafIndex][rank].cost =
                    static_cast<int>(rank * 100000U);
        }

        assignLeaves(candidates, internalGpus, childCount, tree, options);
        return tree;
    }

    void addEdge(BinaryTree& tree, const TreeEdge& edge,
                 std::vector<size_t>& childCount) const {
        tree.edges.push_back(edge);
        ++childCount[edge.parentGpu];
        tree.bottleneckGbps =
            std::min(tree.bottleneckGbps, edge.path.bottleneckGbps);
        tree.sysLinkCount += edge.path.sysLinkCount;
    }

    void assignLeaves(
        const std::vector<std::vector<LeafCandidate>>& candidates,
        const std::vector<size_t>& internalGpus,
        std::vector<size_t>& childCount, BinaryTree& tree,
        const SearchOptions& options) const {
        for (const auto& leafCandidates : candidates) {
            const LeafCandidate* best = nullptr;
            for (const LeafCandidate& candidate : leafCandidates) {
                size_t limit =
                    candidate.parent == tree.rootGpu ? 1U : 2U;
                if (childCount[candidate.parent] >= limit)
                    continue;
                bool lowerLoad =
                    best == nullptr ||
                    childCount[candidate.parent] <
                        childCount[best->parent];
                bool equalLoad =
                    best != nullptr &&
                    childCount[candidate.parent] ==
                        childCount[best->parent];
                if (lowerLoad ||
                    (equalLoad &&
                     detail::betterRoute(detail::scoreOf(candidate.path),
                                         detail::scoreOf(best->path))))
                    best = &candidate;
            }
            if (best == nullptr)
                throw std::runtime_error("balanced leaf attachment failed");
            if (best->path.bottleneckGbps < options.minBandwidthGbps)
                throw std::runtime_error("tree edge below minimum bandwidth");
            TreeEdge edge{best->parent,
                          tree.leafGpus[best->leafIndex], best->path};
            addEdge(tree, edge, childCount);
        }
        (void)internalGpus;
    }

    static void reserveTree(const BinaryTree& tree,
                            std::vector<double>& residual,
                            double minimumBandwidth) {
        std::vector<char> reserved(residual.size(), false);
        for (const TreeEdge& edge : tree.edges)
            for (size_t linkId : edge.path.linkIds)
                if (!reserved[linkId]) {
                residual[linkId] -= minimumBandwidth;
                    reserved[linkId] = true;
                }
    }

    PathResult pathWithResidual(size_t source, size_t destination,
                                const std::vector<double>& residual) const {
        PathOptions options;
        options.residualCapacity = &residual;
        return topology_.findPath(source, destination, options);
    }

    static std::vector<EdgeAllocation>
    allocateFairly(const std::vector<DoubleTreeChannel>& channels,
                   const Topology& topology) {
        std::map<size_t, EdgeAllocation> byLink;
        auto consume = [&](const BinaryTree& tree, size_t channelId) {
            for (const TreeEdge& edge : tree.edges) {
                for (size_t linkId : edge.path.linkIds) {
                    EdgeAllocation& allocation = byLink[linkId];
                    if (allocation.channelIds.empty()) {
                        allocation.linkId = linkId;
                        allocation.capacityGbps =
                            topology.link(linkId).bandwidthGbps;
                    }
                    auto position = std::find(allocation.channelIds.begin(),
                                              allocation.channelIds.end(),
                                              channelId);
                    if (position == allocation.channelIds.end()) {
                        allocation.channelIds.push_back(channelId);
                        allocation.occurrenceCount.push_back(1);
                    } else {
                        (void)position;
                    }
                }
            }
        };

        for (const DoubleTreeChannel& channel : channels) {
            consume(channel.treeA, channel.channelId);
            consume(channel.treeB, channel.channelId);
        }

        std::vector<double> rates(channels.size(), 0.0);
        std::vector<char> active(channels.size(), true);
        size_t activeCount = channels.size();
        while (activeCount > 0) {
            double nextRate = std::numeric_limits<double>::infinity();
            for (const auto& entry : byLink) {
                double activeWeight = 0.0;
                double used = 0.0;
                for (size_t index = 0;
                     index < entry.second.channelIds.size(); ++index) {
                    size_t channelId = entry.second.channelIds[index];
                    double weight = static_cast<double>(
                        entry.second.occurrenceCount[index]);
                    if (active[channelId])
                        activeWeight += weight;
                    else
                        used += rates[channelId] * weight;
                }
                if (activeWeight > 0.0)
                    nextRate = std::min(
                        nextRate,
                        (entry.second.capacityGbps - used) / activeWeight);
            }

            std::vector<char> froze(channels.size(), false);
            for (const auto& entry : byLink) {
                double activeWeight = 0.0;
                double used = 0.0;
                for (size_t index = 0;
                     index < entry.second.channelIds.size(); ++index) {
                    size_t channelId = entry.second.channelIds[index];
                    double weight = static_cast<double>(
                        entry.second.occurrenceCount[index]);
                    if (active[channelId])
                        activeWeight += weight;
                    else
                        used += rates[channelId] * weight;
                }
                if (activeWeight > 0.0) {
                    double linkRate =
                        (entry.second.capacityGbps - used) / activeWeight;
                    if (detail::nearlyEqual(linkRate, nextRate))
                        for (size_t channelId : entry.second.channelIds)
                            if (active[channelId])
                                froze[channelId] = true;
                }
            }

            for (size_t channelId = 0; channelId < channels.size();
                 ++channelId) {
                if (!froze[channelId])
                    continue;
                rates[channelId] = nextRate;
                active[channelId] = false;
                --activeCount;
            }
        }

        for (DoubleTreeChannel& channel :
             const_cast<std::vector<DoubleTreeChannel>&>(channels))
            channel.allocatedRateGbps = rates[channel.channelId];

        std::vector<EdgeAllocation> result;
        for (auto& entry : byLink) {
            for (size_t index = 0; index < entry.second.channelIds.size();
                 ++index)
                entry.second.allocatedGbps +=
                    rates[entry.second.channelIds[index]] *
                    static_cast<double>(entry.second.occurrenceCount[index]);
            result.push_back(entry.second);
        }
        return result;
    }

    const Topology& topology_;
    std::vector<size_t> gpuScope_;
};

} // namespace topo_comm
