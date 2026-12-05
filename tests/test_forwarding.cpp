#include "nsh/forwarding.hpp"

#include <cstdint>
#include <memory>
#include <unordered_map>
#include <vector>

#include "test_framework.hpp"

using namespace nsh;

namespace {

// Minimal topology simulator: SFF names map to forwarders and SF names map to
// service functions. The test driver plays the role of the transport fabric,
// moving the packet between the objects and recording every action.
struct HopRecord {
    std::string node;
    std::string action;
};

class SfcTopology {
public:
    void add_sff(const std::string& name, ServiceFunctionForwarder sff) {
        sffs_.emplace(name, std::make_unique<ServiceFunctionForwarder>(std::move(sff)));
    }

    void add_sf(const std::string& name, ServiceFunction sf) {
        sfs_.emplace(name, std::make_unique<ServiceFunction>(std::move(sf)));
    }

    // Runs one ingress-to-egress cycle starting at an SFF and returns whether
    // the packet was decapsulated or dropped.
    bool run(const std::string& ingress_sff, NshPacket& packet) {
        std::string current_sff = ingress_sff;
        for (int safety = 0; safety < 64; ++safety) {
            SffResult sff_result = sffs_.at(current_sff)->process(packet);
            if (!sff_result.status) {
                trace_.push_back({current_sff, std::string("drop:") +
                                                   error_name(sff_result.status.error())});
                dropped_reason_ = sff_result.status.error();
                return false;
            }

            if (sff_result.decision.action == ForwardAction::Decapsulate) {
                trace_.push_back({current_sff, "decapsulate"});
                decapsulated_ = true;
                return true;
            }
            if (sff_result.decision.action == ForwardAction::ForwardViaTunnel) {
                trace_.push_back({current_sff,
                                  "tunnel:" + sff_result.decision.target});
                current_sff = sff_result.decision.target;
                continue;
            }

            const std::string sf_name = sff_result.decision.target;
            trace_.push_back({current_sff, "deliver:" + sf_name});
            SfResult sf_result = sfs_.at(sf_name)->process(packet);
            if (sf_result.outcome == SfOutcome::Dropped) {
                trace_.push_back({sf_name, std::string("drop:") + error_name(sf_result.error)});
                dropped_reason_ = sf_result.error;
                return false;
            }
            trace_.push_back({sf_name,
                              sf_result.outcome == SfOutcome::Reclassified ? "reclassify"
                              : sf_result.outcome == SfOutcome::ChainTail  ? "chain-tail"
                                                                           : "service"});
            if (sf_result.outcome == SfOutcome::ChainTail) {
                // The packet returns to the SFF, whose FIB must point to the
                // decapsulation action for the current (SPI, SI=0).
                SffResult tail = sffs_.at(current_sff)->process(packet);
                if (!tail.status) {
                    trace_.push_back({current_sff,
                                      std::string("drop:") + error_name(tail.status.error())});
                    dropped_reason_ = tail.status.error();
                    return false;
                }
                CHECK_EQ(tail.decision.action, ForwardAction::Decapsulate);
                trace_.push_back({current_sff, "decapsulate"});
                decapsulated_ = true;
                return true;
            }
        }
        return false;
    }

    const std::vector<HopRecord>& trace() const noexcept { return trace_; }
    NshError dropped_reason() const noexcept { return dropped_reason_; }
    bool decapsulated() const noexcept { return decapsulated_; }

private:
    std::unordered_map<std::string, std::unique_ptr<ServiceFunctionForwarder>> sffs_;
    std::unordered_map<std::string, std::unique_ptr<ServiceFunction>> sfs_;
    std::vector<HopRecord> trace_;
    NshError dropped_reason_ = NshError::Ok;
    bool decapsulated_ = false;
};

}  // namespace

NSH_TEST(forwarding, multi_hop_chain_and_service_index) {
    // SPI 100: firewall(SI=3) -> load-balancer(SI=2) -> nat(SI=1) -> end.
    SffForwardingTable local_table;
    local_table.add_local_delivery(100, 3, "firewall");
    local_table.add_tunnel(100, 2, NextHop{"sff-remote"});

    SffForwardingTable remote_table;
    remote_table.add_local_delivery(100, 2, "load-balancer");
    remote_table.add_local_delivery(100, 1, "nat");
    remote_table.add_chain_end(100, 0);

    SfcTopology topology;
    topology.add_sff("sff-local", ServiceFunctionForwarder(local_table));
    topology.add_sff("sff-remote", ServiceFunctionForwarder(remote_table));
    topology.add_sf("firewall", ServiceFunction("firewall"));
    topology.add_sf("load-balancer", ServiceFunction("load-balancer"));
    topology.add_sf("nat", ServiceFunction("nat"));

    NshPacket packet = NshPacket::make_md2(100, 3, NextProtocol::Ipv4, 10);
    CHECK(topology.run("sff-local", packet));
    CHECK(topology.decapsulated());
    CHECK_EQ(packet.path.spi, 100u);
    CHECK_EQ(packet.path.service_index, 0);
    // Five SFF processings: local deliver, tunnel, two remote delivers, tail.
    CHECK_EQ(packet.base.ttl, 5);

    const auto& trace = topology.trace();
    std::vector<std::string> actions;
    for (const HopRecord& hop : trace) {
        actions.push_back(hop.action);
    }
    const std::vector<std::string> expected = {
        "deliver:firewall", "service",
        "tunnel:sff-remote",
        "deliver:load-balancer", "service",
        "deliver:nat", "chain-tail",
        "decapsulate"};
    CHECK(actions == expected);
}

NSH_TEST(forwarding, reclassification_jumps_to_new_path) {
    SffForwardingTable table;
    table.add_local_delivery(100, 2, "classifier-sf");
    table.add_chain_end(100, 0);
    table.add_local_delivery(200, 2, "deep-inspection");
    table.add_local_delivery(200, 1, "egress-nat");
    table.add_chain_end(200, 0);

    ServiceFunction classifier(
        "classifier-sf", nullptr,
        [](const NshPacket&, uint32_t& new_spi, uint8_t& new_si) -> Status {
            new_spi = 200;
            new_si = 2;  // enter the inspection path at SI 2
            return {};
        });

    SfcTopology topology;
    topology.add_sff("sff-a", ServiceFunctionForwarder(table));
    topology.add_sf("classifier-sf", std::move(classifier));
    topology.add_sf("deep-inspection", ServiceFunction("deep-inspection"));
    topology.add_sf("egress-nat", ServiceFunction("egress-nat"));

    NshPacket packet = NshPacket::make_md2(100, 2, NextProtocol::Ipv4, 20);
    CHECK(topology.run("sff-a", packet));
    CHECK_EQ(packet.path.spi, 200u);
    CHECK_EQ(packet.path.service_index, 0);

    bool saw_reclassify = false;
    for (const HopRecord& hop : topology.trace()) {
        if (hop.node == "classifier-sf" && hop.action == "reclassify") {
            saw_reclassify = true;
        }
    }
    CHECK(saw_reclassify);
}

NSH_TEST(forwarding, ttl_expiry_drops_packet) {
    SffForwardingTable table;
    table.add_tunnel(100, 3, NextHop{"sff-b"});
    table.add_chain_end(100, 0);

    SfcTopology topology;
    topology.add_sff("sff-a", ServiceFunctionForwarder(table));
    topology.add_sff("sff-b", ServiceFunctionForwarder(table));
    topology.add_sf("firewall", ServiceFunction("firewall"));

    // TTL 1 expires at the first SFF before any forwarding lookup.
    NshPacket packet = NshPacket::make_md2(100, 3, NextProtocol::Ipv4, 1);
    CHECK(!topology.run("sff-a", packet));
    CHECK_EQ(topology.dropped_reason(), NshError::TtlExpired);
    CHECK_EQ(packet.base.ttl, 0);

    // An already-zero TTL is likewise rejected without being decremented.
    NshPacket zero_ttl = NshPacket::make_md2(100, 3, NextProtocol::Ipv4, 1);
    zero_ttl.base.ttl = 0;
    CHECK(!topology.run("sff-a", zero_ttl));
    CHECK_EQ(topology.dropped_reason(), NshError::TtlExpired);
    CHECK_EQ(zero_ttl.base.ttl, 0);
}

NSH_TEST(forwarding, service_index_zero_guard) {
    SffForwardingTable table;
    table.add_chain_end(100, 0);

    SfcTopology topology;
    topology.add_sff("sff-a", ServiceFunctionForwarder(table));
    topology.add_sf("firewall", ServiceFunction("firewall"));

    NshPacket packet = NshPacket::make_md2(100, 1, NextProtocol::Ipv4, 5);
    ServiceFunction sf("firewall");
    SfResult result = sf.process(packet);
    CHECK_EQ(result.outcome, SfOutcome::ChainTail);
    CHECK_EQ(packet.path.service_index, 0);

    // Re-entering an SF with SI 0 must be rejected rather than wrapped.
    SfResult rejected = sf.process(packet);
    CHECK_EQ(rejected.outcome, SfOutcome::Dropped);
    CHECK_EQ(rejected.error, NshError::ServiceIndexExpired);
    CHECK_EQ(packet.path.service_index, 0);
}

NSH_TEST(forwarding, unknown_critical_metadata_is_blocked) {
    NshPacket packet = NshPacket::make_md2(100, 2, NextProtocol::Ipv4, 8);
    CHECK(static_cast<bool>(packet.insert_tlv(
        0x0100, 0x7F, std::vector<uint8_t>{0xDE, 0xAD}, true)));
    CHECK(static_cast<bool>(packet.insert_tlv(
        0x0000, 0x01, std::vector<uint8_t>{0x01}, false)));

    // This node only recognizes class 0/type 1; the critical TLV is unknown.
    SffForwardingTable table;
    table.add_tunnel(100, 2, NextHop{"sff-b"});
    ServiceFunctionForwarder sff(table, {{0x0000, 0x01}});

    SffResult blocked = sff.process(packet);
    CHECK(!blocked.status);
    CHECK_EQ(blocked.status.error(), NshError::CriticalUnknownMetadata);

    // Teaching the SFF about the (Class, Type) pair clears the rejection.
    SffForwardingTable permissive_table;
    permissive_table.add_tunnel(100, 2, NextHop{"sff-b"});
    ServiceFunctionForwarder permissive(permissive_table,
                                        {{0x0000, 0x01}, {0x0100, 0x7F}});
    SffResult allowed = permissive.process(packet);
    CHECK(static_cast<bool>(allowed.status));
    CHECK_EQ(allowed.decision.action, ForwardAction::ForwardViaTunnel);

    // Non-critical unknown metadata must never block forwarding.
    NshPacket harmless = NshPacket::make_md2(100, 2, NextProtocol::Ipv4, 8);
    CHECK(static_cast<bool>(harmless.insert_tlv(
        0x0200, 0x10, std::vector<uint8_t>{1, 2, 3, 4}, false)));
    SffResult passed = sff.process(harmless);
    CHECK(static_cast<bool>(passed.status));
}

NSH_TEST(forwarding, in_path_metadata_edits_track_length) {
    SffForwardingTable table;
    table.add_local_delivery(300, 1, "metadata-sf");
    table.add_chain_end(300, 0);

    ServiceFunction editor(
        "metadata-sf", [](NshPacket& packet) -> Status {
            Status inserted = packet.insert_tlv(
                0x0010, 0x01, std::vector<uint8_t>{1, 2, 3, 4, 5}, false);
            if (!inserted) {
                return inserted.error();
            }
            // Grow then shrink the same (Class, Type); Length must follow.
            Status updated = packet.update_tlv(
                0x0010, 0x01, std::vector<uint8_t>{9, 8, 7}, false);
            if (!updated) {
                return updated.error();
            }
            CHECK(packet.find_tlv(0x0010, 0x01) != nullptr);
            CHECK(packet.delete_tlv(0x0010, 0x01));
            CHECK(packet.find_tlv(0x0010, 0x01) == nullptr);

            // Leave one persistent TLV behind for downstream wire validation.
            return packet.insert_tlv(0x0020, 0x02, std::vector<uint8_t>{0x42}, true);
        });

    SfcTopology topology;
    topology.add_sff("sff-a",
                     ServiceFunctionForwarder(table, {{0x0020, 0x02}}));
    topology.add_sf("metadata-sf", std::move(editor));

    NshPacket packet = NshPacket::make_md2(300, 1, NextProtocol::Ethernet, 16);
    CHECK_EQ(packet.nsh_length_words(), 0x02);
    CHECK(topology.run("sff-a", packet));
    CHECK_EQ(packet.path.service_index, 0);

    // One TLV remains: 4-byte header + 1 payload byte padded to 4 -> 8 bytes.
    CHECK_EQ(packet.variable_contexts().size(), 1u);
    CHECK_EQ(packet.nsh_byte_size(), 16u);
    CHECK_EQ(packet.nsh_length_words(), 0x04);

    auto wire = packet.encode();
    CHECK(static_cast<bool>(wire));
    CHECK_EQ(wire.value().size(), 16u);
    auto reparsed = NshPacket::decode(wire.value());
    CHECK(static_cast<bool>(reparsed));
    CHECK_EQ(reparsed.value().nsh_length_words(), 0x04);
    CHECK(reparsed.value().variable_contexts().front().critical);
}
