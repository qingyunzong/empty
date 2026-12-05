#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "nsh/nsh_packet.hpp"

namespace nsh {

// Forwarding information base key (RFC 8300 Section 2.3): an SFF selects the
// next treatment solely from the (SPI, SI) pair.
struct ServicePathKey {
    uint32_t spi = 0;
    uint8_t service_index = 0;

    bool operator==(const ServicePathKey& other) const noexcept {
        return spi == other.spi && service_index == other.service_index;
    }
};

struct ServicePathKeyHash {
    std::size_t operator()(const ServicePathKey& key) const noexcept {
        return (static_cast<std::size_t>(key.spi) << 8) ^ key.service_index;
    }
};

// Logical next-hop identifiers. In a real vSwitch these would map to tunnel
// encapsulation state (VXLAN-GPE/GRE/MPLS); the library stays transport
// independent and only carries the opaque name.
struct NextHop {
    std::string tunnel_endpoint;

    bool valid() const noexcept { return !tunnel_endpoint.empty(); }
};

enum class ForwardAction {
    DeliverToServiceFunction,  // local SF attached to this SFF
    ForwardViaTunnel,          // send to a remote SFF through a tunnel
    Decapsulate,               // chain tail: strip NSH and hand payload onward
};

struct ForwardingEntry {
    ForwardAction action = ForwardAction::ForwardViaTunnel;
    std::string service_function_name;  // populated for local delivery
    NextHop next_hop;                   // populated for tunnel forwarding
};

struct ForwardingDecision {
    ForwardAction action = ForwardAction::ForwardViaTunnel;
    std::string target;
};

// (SPI, SI) lookup table owned by an SFF.
class SffForwardingTable {
public:
    void add_entry(ServicePathKey key, ForwardingEntry entry);
    void add_local_delivery(uint32_t spi, uint8_t service_index, std::string service_function_name);
    void add_tunnel(uint32_t spi, uint8_t service_index, NextHop next_hop);
    void add_chain_end(uint32_t spi, uint8_t service_index);
    bool erase(ServicePathKey key);
    const ForwardingEntry* lookup(ServicePathKey key) const;
    std::size_t size() const noexcept { return entries_.size(); }

private:
    std::unordered_map<ServicePathKey, ForwardingEntry, ServicePathKeyHash> entries_;
};

// SFF processing outcome. The error field carries the first failure reason
// (TTL expiry, critical unknown metadata, missing FIB entry) and the decision
// is only meaningful when the status is Ok.
struct SffResult {
    Status status;
    ForwardingDecision decision;
};

class ServiceFunctionForwarder {
public:
    explicit ServiceFunctionForwarder(SffForwardingTable table,
                                      std::vector<std::pair<uint16_t, uint8_t>> recognized = {})
        : table_(std::move(table)), recognized_metadata_(std::move(recognized)) {}

    // RFC 8300 Section 2.2 TTL processing plus the (SPI, SI) lookup. The
    // packet is mutated in place (TTL decrement, wrap at zero to 63).
    SffResult process(NshPacket& packet) const;

    void recognize(uint16_t metadata_class, uint8_t type) {
        recognized_metadata_.emplace_back(metadata_class, type);
    }

    const SffForwardingTable& table() const noexcept { return table_; }

private:
    SffForwardingTable table_;
    std::vector<std::pair<uint16_t, uint8_t>> recognized_metadata_;
};

// Result of an SF invocation. When dropped, the data plane MUST discard the
// packet; when at the chain tail the SFF will decapsulate on return.
enum class SfOutcome {
    Continue,       // SI decremented, packet returns to the SFF
    Reclassified,   // SF moved the packet onto a new service path
    ChainTail,      // SI reached zero after processing, awaiting decapsulation
    Dropped,        // TTL/SI guard tripped, packet must be discarded
};

struct SfResult {
    SfOutcome outcome = SfOutcome::Dropped;
    NshError error = NshError::Ok;
};

// A service node performs local processing through an optional callback, then
// applies the RFC 8300 Service Index rules. Reclassification (RFC 9015) is
// expressed by a callback that rewrites (SPI, SI) before the SI decrement.
using SfProcessingHook = std::function<Status(NshPacket&)>;
using SfReclassificationHook =
    std::function<Status(const NshPacket&, uint32_t& new_spi, uint8_t& new_service_index)>;

class ServiceFunction {
public:
    explicit ServiceFunction(std::string name, SfProcessingHook hook = nullptr,
                             SfReclassificationHook reclassifier = nullptr)
        : name_(std::move(name)),
          hook_(std::move(hook)),
          reclassifier_(std::move(reclassifier)) {}

    const std::string& name() const noexcept { return name_; }

    // Runs the local service logic and then decrements SI. Packets that enter
    // with SI == 0 or TTL == 0 are rejected to guarantee loop prevention.
    SfResult process(NshPacket& packet) const;

private:
    std::string name_;
    SfProcessingHook hook_;
    SfReclassificationHook reclassifier_;
};

}  // namespace nsh
