#pragma once

#include <cstdint>
#include <vector>

#include "trill/common.hpp"
#include "trill/distribution_tree.hpp"
#include "trill/header.hpp"
#include "trill/nickname_allocator.hpp"

namespace trill {

enum class TransitStatus {
    kForward,
    kDrop,
};

struct TransitResult {
    TransitStatus status = TransitStatus::kDrop;
    HeaderError headerError = HeaderError::kNone;
    MulticastDropReason dropReason = MulticastDropReason::kNone;
    TrillHeader header{};
    std::vector<PortId> egressPorts;
};

// A single embedded RBridge instance: validates and decrements TRILL headers
// and drives the multicast RPF/pruning/AF control plane.
class RBridge {
public:
    explicit RBridge(Nickname localNickname);

    Nickname localNickname() const noexcept { return localNickname_; }
    DistributionTreeEngine& multicastEngine() noexcept { return engine_; }
    const DistributionTreeEngine& multicastEngine() const noexcept {
        return engine_;
    }

    // Parses and hop-decrements a received frame. A unicast frame that
    // survives is forwarded toward the egress nickname; a multicast frame is
    // additionally RPF checked and pruned to the returned branches.
    TransitResult receive(std::vector<std::uint8_t>& frame, PortId ingressPort,
                          VlanId innerVlan);

    // Builds a TRILL frame from an inner payload and a configured header.
    // Returns an empty vector when the header cannot be encoded or local
    // injection is forbidden by the Appointed Forwarder policy.
    std::vector<std::uint8_t> encapsulate(const TrillHeader& header,
                                          const std::uint8_t* payload,
                                          std::size_t payloadSize,
                                          PortId ingressPort, VlanId innerVlan);

private:
    Nickname localNickname_;
    DistributionTreeEngine engine_;
};

}  // namespace trill
