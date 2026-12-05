#include "nsh/forwarding.hpp"

namespace nsh {

void SffForwardingTable::add_entry(ServicePathKey key, ForwardingEntry entry) {
    entries_[key] = std::move(entry);
}

void SffForwardingTable::add_local_delivery(uint32_t spi, uint8_t service_index,
                                            std::string service_function_name) {
    ForwardingEntry entry;
    entry.action = ForwardAction::DeliverToServiceFunction;
    entry.service_function_name = std::move(service_function_name);
    entries_[ServicePathKey{spi, service_index}] = std::move(entry);
}

void SffForwardingTable::add_tunnel(uint32_t spi, uint8_t service_index, NextHop next_hop) {
    ForwardingEntry entry;
    entry.action = ForwardAction::ForwardViaTunnel;
    entry.next_hop = std::move(next_hop);
    entries_[ServicePathKey{spi, service_index}] = std::move(entry);
}

void SffForwardingTable::add_chain_end(uint32_t spi, uint8_t service_index) {
    ForwardingEntry entry;
    entry.action = ForwardAction::Decapsulate;
    entries_[ServicePathKey{spi, service_index}] = std::move(entry);
}

bool SffForwardingTable::erase(ServicePathKey key) { return entries_.erase(key) != 0; }

const ForwardingEntry* SffForwardingTable::lookup(ServicePathKey key) const {
    const auto found = entries_.find(key);
    if (found == entries_.end()) {
        return nullptr;
    }
    return &found->second;
}

SffResult ServiceFunctionForwarder::process(NshPacket& packet) const {
    // RFC 8300 Section 2.2: an SFF MUST discard packets that arrive with TTL 0.
    if (packet.base.ttl == 0) {
        return {NshError::TtlExpired, {}};
    }

    // Each SFF decrements TTL prior to the forwarding lookup; decrementing 0
    // wraps to 63 but that case is rejected above.
    packet.base.ttl = static_cast<uint8_t>(packet.base.ttl - 1u);
    if (packet.base.ttl == 0) {
        return {NshError::TtlExpired, {}};
    }

    // Critical unknown metadata blocks forwarding (RFC 8300 Section 2.5.1).
    if (packet.has_unknown_critical(recognized_metadata_)) {
        return {NshError::CriticalUnknownMetadata, {}};
    }

    const ServicePathKey key{packet.path.spi, packet.path.service_index};
    const ForwardingEntry* entry = table_.lookup(key);
    if (entry == nullptr) {
        return {NshError::NoForwardingEntry, {}};
    }

    ForwardingDecision decision;
    decision.action = entry->action;
    switch (entry->action) {
        case ForwardAction::DeliverToServiceFunction:
            decision.target = entry->service_function_name;
            break;
        case ForwardAction::ForwardViaTunnel:
            decision.target = entry->next_hop.tunnel_endpoint;
            if (decision.target.empty()) {
                return {NshError::NoForwardingEntry, {}};
            }
            break;
        case ForwardAction::Decapsulate:
            decision.target.clear();
            break;
    }
    return {NshError::Ok, decision};
}

SfResult ServiceFunction::process(NshPacket& packet) const {
    // Defensive loop guards: an expired SI or TTL never enters service logic.
    if (packet.path.service_index == 0) {
        return {SfOutcome::Dropped, NshError::ServiceIndexExpired};
    }
    if (packet.base.ttl == 0) {
        return {SfOutcome::Dropped, NshError::TtlExpired};
    }

    if (hook_) {
        Status hook_status = hook_(packet);
        if (!hook_status) {
            return {SfOutcome::Dropped, hook_status.error()};
        }
    }

    bool reclassified = false;
    if (reclassifier_) {
        uint32_t new_spi = packet.path.spi;
        uint8_t new_si = packet.path.service_index;
        Status reclass_status = reclassifier_(packet, new_spi, new_si);
        if (!reclass_status) {
            return {SfOutcome::Dropped, reclass_status.error()};
        }
        if (new_spi != packet.path.spi || new_si != packet.path.service_index) {
            Status apply_status = packet.reclassify(new_spi, new_si);
            if (!apply_status) {
                return {SfOutcome::Dropped, apply_status.error()};
            }
            reclassified = true;
        }
    }

    // Reclassification may have rewritten (SPI, SI); validate the new state
    // before applying the standard post-service SI decrement.
    if (packet.path.spi > kMaxSpi || packet.path.service_index == 0 ||
        packet.path.service_index > kMaxSi) {
        return {SfOutcome::Dropped, NshError::InvalidField};
    }

    const uint8_t previous_index = packet.path.service_index;
    packet.path.service_index = static_cast<uint8_t>(previous_index - 1u);
    if (previous_index == 1) {
        return {SfOutcome::ChainTail, NshError::ChainEnd};
    }
    return {reclassified ? SfOutcome::Reclassified : SfOutcome::Continue, NshError::Ok};
}

}  // namespace nsh
