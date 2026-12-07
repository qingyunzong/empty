#pragma once

#include <bitset>
#include <set>
#include <unordered_map>
#include <vector>

#include "trill/common.hpp"

namespace trill {

constexpr std::size_t kVlanBitmapSize = 4095;  // VLANs 1..4094.

enum class MulticastDropReason {
    kNone,
    kUnknownTree,
    kRpfFailed,
    kNoInterestedBranch,
};

const char* toString(MulticastDropReason reason) noexcept;

struct MulticastDecision {
    bool accepted = false;
    MulticastDropReason dropReason = MulticastDropReason::kNone;
    std::vector<PortId> egressPorts;
};

// Per-tree state: the root nickname, the only valid incoming port for each
// ingress RBridge (RPF adjacency), and the set of VLANs subscribed to on each
// downstream branch.
class DistributionTree {
public:
    explicit DistributionTree(Nickname rootNickname);

    Nickname root() const noexcept { return rootNickname_; }

    // Records the unique upstream port through which traffic from
    // `ingressNickname` is allowed to arrive on this tree.
    void setRpfPort(Nickname ingressNickname, PortId port);
    void clearRpfPort(Nickname ingressNickname);
    PortId rpfPort(Nickname ingressNickname) const;  // 0 when unconfigured.
    bool isValidRpf(Nickname ingressNickname, PortId port) const;

    void addVlanInterest(PortId port, VlanId vlan);
    void removeVlanInterest(PortId port, VlanId vlan);
    void setVlanInterest(PortId port, const std::set<VlanId>& vlans);
    bool isInterested(PortId port, VlanId vlan) const;

    // Downstream ports that have at least one active VLAN subscription.
    std::vector<PortId> subscribedPorts(VlanId vlan) const;

private:
    Nickname rootNickname_;
    std::unordered_map<Nickname, PortId> rpfPorts_;
    std::unordered_map<PortId, std::bitset<kVlanBitmapSize>> interest_;
};

// Local RBridge control-plane engine combining RPF enforcement, per-VLAN
// branch pruning and shared-link Appointed Forwarder gating.
class DistributionTreeEngine {
public:
    DistributionTreeEngine() = default;

    void addTree(Nickname rootNickname);
    void removeTree(Nickname rootNickname);
    bool hasTree(Nickname rootNickname) const;
    DistributionTree* tree(Nickname rootNickname);

    void setRpfPort(Nickname rootNickname, Nickname ingressNickname, PortId port);

    void addVlanInterest(Nickname rootNickname, PortId port, VlanId vlan);
    void removeVlanInterest(Nickname rootNickname, PortId port, VlanId vlan);

    // Appointed Forwarder state for a shared-link port and VLAN.
    void setAppointedForwarder(PortId port, VlanId vlan, bool isForwarder);
    bool isAppointedForwarder(PortId port, VlanId vlan) const;

    // Local end-station frames may only enter the TRILL campus on a port that
    // is the appointed forwarder for the frame's VLAN.
    bool allowLocalIngress(PortId port, VlanId vlan) const;

    // Processes an M=1 frame arriving on `ingressPort`. The frame is dropped
    // unless the port is the valid RPF adjacency for `ingressNickname` on the
    // given tree; surviving copies are pruned by VLAN interest and AF role.
    MulticastDecision processMulticast(Nickname treeRootNickname,
                                       Nickname ingressNickname,
                                       PortId ingressPort, VlanId innerVlan);

private:
    std::unordered_map<Nickname, DistributionTree> trees_;
    std::unordered_map<PortId, std::bitset<kVlanBitmapSize>> appointedForwarders_;
};

}  // namespace trill
