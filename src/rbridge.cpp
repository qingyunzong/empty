#include "trill/rbridge.hpp"

namespace trill {

RBridge::RBridge(Nickname localNickname) : localNickname_(localNickname) {}

TransitResult RBridge::receive(std::vector<std::uint8_t>& frame,
                               PortId ingressPort, VlanId innerVlan) {
    TransitResult result;

    HeaderError decodeError = decodeHeader(frame, result.header);
    if (decodeError != HeaderError::kNone) {
        result.status = TransitStatus::kDrop;
        result.headerError = decodeError;
        return result;
    }

    // Hop count is decremented at every transit RBridge; a result of zero
    // means the frame has exceeded its scope and must be discarded.
    HeaderError hopError = decrementHopCount(frame.data(), frame.size());
    if (hopError != HeaderError::kNone) {
        result.status = TransitStatus::kDrop;
        result.headerError = hopError;
        return result;
    }
    result.header.hopCount =
        static_cast<std::uint8_t>(result.header.hopCount - 1u);

    if (!result.header.multicast) {
        result.status = TransitStatus::kForward;
        return result;
    }

    MulticastDecision decision = engine_.processMulticast(
        result.header.egressNickname, result.header.ingressNickname,
        ingressPort, innerVlan);
    result.egressPorts = decision.egressPorts;
    result.dropReason = decision.dropReason;
    result.status = decision.accepted && !decision.egressPorts.empty()
                        ? TransitStatus::kForward
                        : TransitStatus::kDrop;
    return result;
}

std::vector<std::uint8_t> RBridge::encapsulate(
    const TrillHeader& header, const std::uint8_t* payload,
    std::size_t payloadSize, PortId ingressPort, VlanId innerVlan) {
    if (!engine_.allowLocalIngress(ingressPort, innerVlan)) {
        return {};
    }

    std::vector<std::uint8_t> encoded = encodeHeader(header);
    if (encoded.empty()) {
        return {};
    }
    if (payload != nullptr && payloadSize > 0) {
        encoded.insert(encoded.end(), payload, payload + payloadSize);
    }
    return encoded;
}

}  // namespace trill
