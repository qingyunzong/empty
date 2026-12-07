#include "trill/distribution_tree.hpp"

#include <algorithm>

namespace trill {

namespace {

bool bitmapIndex(VlanId vlan, std::size_t& index) {
    if (!isValidVlan(vlan)) {
        return false;
    }
    index = static_cast<std::size_t>(vlan) - 1u;
    return true;
}

}  // namespace

const char* toString(MulticastDropReason reason) noexcept {
    switch (reason) {
        case MulticastDropReason::kNone:
            return "none";
        case MulticastDropReason::kUnknownTree:
            return "unknown distribution tree";
        case MulticastDropReason::kRpfFailed:
            return "RPF check failed on ingress port";
        case MulticastDropReason::kNoInterestedBranch:
            return "no downstream branch interested in the VLAN";
    }
    return "unknown multicast drop reason";
}

DistributionTree::DistributionTree(Nickname rootNickname)
    : rootNickname_(rootNickname) {}

void DistributionTree::setRpfPort(Nickname ingressNickname, PortId port) {
    rpfPorts_[ingressNickname] = port;
}

void DistributionTree::clearRpfPort(Nickname ingressNickname) {
    rpfPorts_.erase(ingressNickname);
}

PortId DistributionTree::rpfPort(Nickname ingressNickname) const {
    auto found = rpfPorts_.find(ingressNickname);
    return found == rpfPorts_.end() ? 0 : found->second;
}

bool DistributionTree::isValidRpf(Nickname ingressNickname, PortId port) const {
    auto found = rpfPorts_.find(ingressNickname);
    return found != rpfPorts_.end() && found->second == port;
}

void DistributionTree::addVlanInterest(PortId port, VlanId vlan) {
    std::size_t index = 0;
    if (bitmapIndex(vlan, index)) {
        interest_[port].set(index);
    }
}

void DistributionTree::removeVlanInterest(PortId port, VlanId vlan) {
    std::size_t index = 0;
    if (!bitmapIndex(vlan, index)) {
        return;
    }
    auto found = interest_.find(port);
    if (found != interest_.end()) {
        found->second.reset(index);
    }
}

void DistributionTree::setVlanInterest(PortId port,
                                       const std::set<VlanId>& vlans) {
    std::bitset<kVlanBitmapSize> bitmap;
    for (VlanId vlan : vlans) {
        std::size_t index = 0;
        if (bitmapIndex(vlan, index)) {
            bitmap.set(index);
        }
    }
    interest_[port] = bitmap;
}

bool DistributionTree::isInterested(PortId port, VlanId vlan) const {
    std::size_t index = 0;
    if (!bitmapIndex(vlan, index)) {
        return false;
    }
    auto found = interest_.find(port);
    return found != interest_.end() && found->second.test(index);
}

std::vector<PortId> DistributionTree::subscribedPorts(VlanId vlan) const {
    std::size_t index = 0;
    if (!bitmapIndex(vlan, index)) {
        return {};
    }
    std::vector<PortId> ports;
    for (const auto& entry : interest_) {
        if (entry.second.test(index)) {
            ports.push_back(entry.first);
        }
    }
    std::sort(ports.begin(), ports.end());
    return ports;
}

void DistributionTreeEngine::addTree(Nickname rootNickname) {
    trees_.emplace(rootNickname, DistributionTree(rootNickname));
}

void DistributionTreeEngine::removeTree(Nickname rootNickname) {
    trees_.erase(rootNickname);
}

bool DistributionTreeEngine::hasTree(Nickname rootNickname) const {
    return trees_.find(rootNickname) != trees_.end();
}

DistributionTree* DistributionTreeEngine::tree(Nickname rootNickname) {
    auto found = trees_.find(rootNickname);
    return found == trees_.end() ? nullptr : &found->second;
}

void DistributionTreeEngine::setRpfPort(Nickname rootNickname,
                                        Nickname ingressNickname, PortId port) {
    auto found = trees_.find(rootNickname);
    if (found != trees_.end()) {
        found->second.setRpfPort(ingressNickname, port);
    }
}

void DistributionTreeEngine::addVlanInterest(Nickname rootNickname, PortId port,
                                             VlanId vlan) {
    auto found = trees_.find(rootNickname);
    if (found != trees_.end()) {
        found->second.addVlanInterest(port, vlan);
    }
}

void DistributionTreeEngine::removeVlanInterest(Nickname rootNickname,
                                                PortId port, VlanId vlan) {
    auto found = trees_.find(rootNickname);
    if (found != trees_.end()) {
        found->second.removeVlanInterest(port, vlan);
    }
}

void DistributionTreeEngine::setAppointedForwarder(PortId port, VlanId vlan,
                                                   bool isForwarder) {
    std::size_t index = 0;
    if (!bitmapIndex(vlan, index)) {
        return;
    }
    auto& bitmap = appointedForwarders_[port];
    if (isForwarder) {
        bitmap.set(index);
    } else {
        bitmap.reset(index);
    }
}

bool DistributionTreeEngine::isAppointedForwarder(PortId port,
                                                   VlanId vlan) const {
    std::size_t index = 0;
    if (!bitmapIndex(vlan, index)) {
        return false;
    }
    auto found = appointedForwarders_.find(port);
    return found != appointedForwarders_.end() && found->second.test(index);
}

bool DistributionTreeEngine::allowLocalIngress(PortId port, VlanId vlan) const {
    return isAppointedForwarder(port, vlan);
}

MulticastDecision DistributionTreeEngine::processMulticast(
    Nickname treeRootNickname, Nickname ingressNickname, PortId ingressPort,
    VlanId innerVlan) {
    MulticastDecision decision;

    auto treeIt = trees_.find(treeRootNickname);
    if (treeIt == trees_.end()) {
        decision.accepted = false;
        decision.dropReason = MulticastDropReason::kUnknownTree;
        return decision;
    }

    DistributionTree& distributionTree = treeIt->second;
    if (!distributionTree.isValidRpf(ingressNickname, ingressPort)) {
        decision.accepted = false;
        decision.dropReason = MulticastDropReason::kRpfFailed;
        return decision;
    }

    std::vector<PortId> candidates =
        distributionTree.subscribedPorts(innerVlan);
    for (PortId port : candidates) {
        if (port == ingressPort) {
            continue;  // Never hairpin a frame back to its ingress port.
        }
        if (!isAppointedForwarder(port, innerVlan)) {
            continue;  // Only the AF may decapsulate onto a shared link.
        }
        decision.egressPorts.push_back(port);
    }

    decision.accepted = true;
    decision.dropReason = decision.egressPorts.empty()
                              ? MulticastDropReason::kNoInterestedBranch
                              : MulticastDropReason::kNone;
    return decision;
}

}  // namespace trill
