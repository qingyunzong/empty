#include "test_framework.hpp"

#include "lisp/lisp.hpp"

#include <map>
#include <string>

using namespace lisp;
using namespace std::chrono_literals;

namespace {

Locator iloc(const std::string& label, const std::string& rloc, uint8_t priority,
              uint8_t weight, bool up = true) {
    Locator l;
    l.label = label;
    l.rloc = *IpAddress::parse(rloc);
    l.priority = priority;
    l.weight = weight;
    l.up = up;
    return l;
}

IpAddress addr4(uint32_t value) {
    IpAddress addr;
    addr.af = AddressFamily::IPv4;
    addr.bytes[0] = static_cast<uint8_t>((value >> 24) & 0xFF);
    addr.bytes[1] = static_cast<uint8_t>((value >> 16) & 0xFF);
    addr.bytes[2] = static_cast<uint8_t>((value >> 8) & 0xFF);
    addr.bytes[3] = static_cast<uint8_t>(value & 0xFF);
    return addr;
}

Flow flow_for(uint32_t seed, const IpAddress& dst) {
    Flow flow;
    uint32_t x = seed * 2246822519u;
    flow.src = addr4(x ^ 0x0A000001u);
    flow.dst = dst;
    flow.src_port = static_cast<uint16_t>(seed);
    flow.dst_port = static_cast<uint16_t>(seed >> 16);
    flow.protocol = 17;
    return flow;
}

void test_negative_cache_hit_actions_end_to_end() {
    auto clock = std::make_shared<ManualClock>();
    LispForwarder forwarder(clock);

    forwarder.cache().insert_negative(*IpPrefix::parse("10.0.0.0/8"),
                                      NegativeAction::Drop, 600s, true);
    forwarder.cache().insert_negative(*IpPrefix::parse("192.0.2.0/24"),
                                      NegativeAction::NativelyForward, 60s);
    forwarder.cache().insert_negative(*IpPrefix::parse("198.51.100.0/24"),
                                      NegativeAction::SendMapRequest, 60s);

    RouteDecision drop =
        forwarder.route(*IpAddress::parse("10.250.1.1"), flow_for(1, *IpAddress::parse("10.250.1.1")));
    LISP_CHECK_EQ(drop.kind, RouteKind::Negative);
    LISP_CHECK(drop.should_drop());
    LISP_CHECK_EQ(drop.negative_action, NegativeAction::Drop);

    RouteDecision native = forwarder.route(*IpAddress::parse("192.0.2.77"),
                                          flow_for(2, *IpAddress::parse("192.0.2.77")));
    LISP_CHECK_EQ(native.kind, RouteKind::Negative);
    LISP_CHECK(native.should_natively_forward());

    RouteDecision smr = forwarder.route(*IpAddress::parse("198.51.100.9"),
                                         flow_for(3, *IpAddress::parse("198.51.100.9")));
    LISP_CHECK_EQ(smr.kind, RouteKind::Negative);
    LISP_CHECK(smr.should_send_map_request());

    // Unknown prefix with no entry is a Miss -> Map-Request.
    RouteDecision miss = forwarder.route(*IpAddress::parse("203.0.113.5"),
                                        flow_for(4, *IpAddress::parse("203.0.113.5")));
    LISP_CHECK_EQ(miss.kind, RouteKind::Miss);
    LISP_CHECK(miss.should_send_map_request());
}

void test_more_specific_mapping_overrides_negative_end_to_end() {
    LispForwarder forwarder(std::make_shared<ManualClock>());
    forwarder.cache().insert_negative(*IpPrefix::parse("10.0.0.0/8"),
                                      NegativeAction::Drop, 600s);
    forwarder.cache().insert_mapping(
        *IpPrefix::parse("10.1.0.0/16"),
        {iloc("edge", "198.51.100.7", 1, 1)}, 600s, 42, true);

    RouteDecision inside =
        forwarder.route(*IpAddress::parse("10.1.5.5"), flow_for(10, *IpAddress::parse("10.1.5.5")));
    LISP_CHECK_EQ(inside.kind, RouteKind::Forward);
    LISP_CHECK(inside.locator != nullptr);
    LISP_CHECK_EQ(inside.locator->rloc.to_string(), std::string("198.51.100.7"));

    RouteDecision sibling =
        forwarder.route(*IpAddress::parse("10.9.9.9"), flow_for(11, *IpAddress::parse("10.9.9.9")));
    LISP_CHECK_EQ(sibling.kind, RouteKind::Negative);
    LISP_CHECK(sibling.should_drop());
}

void test_primary_backup_priority_failover_end_to_end() {
    auto clock = std::make_shared<ManualClock>();
    LispForwarder forwarder(clock);
    IpPrefix prefix = *IpPrefix::parse("172.20.0.0/16");
    forwarder.cache().insert_mapping(prefix,
                                     {iloc("P1-A", "192.0.2.10", 1, 10),
                                      iloc("P1-B", "192.0.2.11", 1, 10),
                                      iloc("P2-C", "198.51.100.20", 2, 1),
                                      iloc("P2-D", "198.51.100.21", 2, 1),
                                      iloc("RESERVED", "203.0.113.30", 255, 100)},
                                     600s, 3, true);

    auto labels = [&](uint32_t seed) -> std::string {
        IpAddress dst = addr4(0xAC140000u | (seed & 0xFFFF));  // 172.20.x.x
        RouteDecision decision = forwarder.route(dst, flow_for(seed, dst));
        LISP_CHECK_EQ(decision.kind, RouteKind::Forward);
        return decision.locator ? decision.locator->label : std::string("<none>");
    };

    for (uint32_t i = 1; i <= 300; ++i) {
        std::string label = labels(i);
        LISP_CHECK(label == "P1-A" || label == "P1-B");
    }

    // Both primary RLOCs fail probing -> degrade to priority 2 set.
    LISP_CHECK(forwarder.report_locator_probe(prefix, *IpAddress::parse("192.0.2.10"), false));
    LISP_CHECK(forwarder.report_locator_probe(prefix, *IpAddress::parse("192.0.2.11"), false));
    for (uint32_t i = 1; i <= 300; ++i) {
        std::string label = labels(1000 + i);
        LISP_CHECK(label == "P2-C" || label == "P2-D");
    }

    // Primary A recovers; B stays Down -> traffic returns to P1-A exclusively.
    LISP_CHECK(forwarder.report_locator_probe(prefix, *IpAddress::parse("192.0.2.10"), true));
    for (uint32_t i = 1; i <= 200; ++i) {
        LISP_CHECK_EQ(labels(2000 + i), std::string("P1-A"));
    }

    // TTL expiry turns the entry into a miss.
    clock->advance(601s);
    RouteDecision expired =
        forwarder.route(*IpAddress::parse("172.20.1.1"),
                        flow_for(9999, *IpAddress::parse("172.20.1.1")));
    LISP_CHECK_EQ(expired.kind, RouteKind::Miss);
}

void test_weighted_sharing_precision_through_forwarder() {
    LispForwarder forwarder(std::make_shared<ManualClock>());
    IpPrefix prefix = *IpPrefix::parse("172.30.0.0/16");
    forwarder.cache().insert_mapping(prefix,
                                     {iloc("A", "192.0.2.1", 1, 1),
                                      iloc("B", "192.0.2.2", 1, 3)},
                                     600s, 1, true);

    const size_t flows = 20000;
    std::map<std::string, size_t> counts;
    for (uint32_t i = 1; i <= flows; ++i) {
        IpAddress dst = addr4(0xAC1E0000u | ((i * 2654435761u) & 0xFFFF));  // 172.30.x.x
        RouteDecision decision = forwarder.route(dst, flow_for(i, dst));
        LISP_CHECK_EQ(decision.kind, RouteKind::Forward);
        if (decision.locator) ++counts[decision.locator->label];
    }
    double frac_a = static_cast<double>(counts["A"]) / static_cast<double>(flows);
    std::printf("    forwarder weighted share A=%.4f B=%.4f\n", frac_a,
                static_cast<double>(counts["B"]) / flows);
    LISP_CHECK_NEAR(frac_a, 0.25, 0.02);
}

void test_map_version_wrap_header_triggers_smr() {
    LispForwarder forwarder(std::make_shared<ManualClock>());
    IpPrefix prefix = *IpPrefix::parse("10.10.0.0/16");
    forwarder.cache().insert_mapping(prefix,
                                     {iloc("R1", "192.0.2.1", 1, 1),
                                      iloc("R2", "192.0.2.2", 1, 1)},
                                     600s, /*version=*/4090, true);

    // Outbound header is built from the cached (pre-wrap) version and LSB.
    IpAddress dst = *IpAddress::parse("10.10.7.7");
    RouteDecision decision = forwarder.route(dst, flow_for(77, dst));
    LISP_CHECK_EQ(decision.kind, RouteKind::Forward);

    LispHeader header = forwarder.build_header(decision);
    LISP_CHECK(header.v);
    LISP_CHECK(header.l);
    LISP_CHECK_EQ(header.dest_map_version, static_cast<uint16_t>(4090));
    LISP_CHECK_EQ(header.locator_status_bits, 0b11u);  // both RLOCs Up

    std::array<uint8_t, 8> wire = header.bytes();
    LispHeader decoded = LispHeader::decode(wire);
    LISP_CHECK_EQ(decoded.dest_map_version, static_cast<uint16_t>(4090));
    LISP_CHECK_EQ(decoded.locator_status_bits, 0b11u);
    // Byte-level layout: flags V|L = 0x50; dst version 4090 = 0xFFA sits in
    // the low 12 bits of the middle word with src=0 -> middle = 0x0FFA.
    LISP_CHECK_EQ(wire[0], 0x50u);
    LISP_CHECK_EQ(wire[1], 0x00u);
    LISP_CHECK_EQ(wire[2], 0x0Fu);
    LISP_CHECK_EQ(wire[3], 0xFAu);

    // The remote mapping rolls over 4095 -> 1 -> 5; a peer header advertises
    // version 5.  The monitor detects the circularly-newer version and
    // queues an SMR refresh for the prefix.
    VersionRelation relation = forwarder.observe_peer_version(prefix, 5);
    LISP_CHECK_EQ(relation, VersionRelation::ObservedNewer);
    std::vector<SmrRequest> requests = forwarder.take_pending_smr();
    LISP_CHECK_EQ(requests.size(), 1u);
    LISP_CHECK_EQ(requests[0].cached_version, static_cast<uint16_t>(4090));
    LISP_CHECK_EQ(requests[0].observed_version, static_cast<uint16_t>(5));
    LISP_CHECK_EQ(requests[0].prefix, prefix.to_string());

    // Same path driven through an actual decoded LISP header carrying the
    // post-wrap Null-skipped value 1.
    LispHeader peer_header = make_version_header(0, 1, 0, false);
    LispHeader peer_decoded = LispHeader::decode(peer_header.bytes());
    LISP_CHECK_EQ(peer_decoded.dest_map_version, static_cast<uint16_t>(1));
    relation = forwarder.observe_peer_version(prefix, peer_decoded.dest_map_version);
    LISP_CHECK_EQ(relation, VersionRelation::ObservedNewer);
    requests = forwarder.take_pending_smr();
    LISP_CHECK_EQ(requests.size(), 1u);
    LISP_CHECK_EQ(requests[0].observed_version, static_cast<uint16_t>(1));

    // A stale/older advertisement must not trigger another refresh.
    relation = forwarder.observe_peer_version(prefix, 3000);
    LISP_CHECK_EQ(relation, VersionRelation::ObservedOlder);
    LISP_CHECK_EQ(forwarder.take_pending_smr().size(), 0u);
}

void test_ipv6_forwarding_path() {
    LispForwarder forwarder(std::make_shared<ManualClock>());
    forwarder.cache().insert_mapping(
        *IpPrefix::parse("2001:db8::/32"),
        {iloc("v6-rloc", "2001:db8:1::1", 1, 1)}, 60s, 9, true);

    Flow flow;
    flow.dst = *IpAddress::parse("2001:db8:abcd::1");
    flow.src = *IpAddress::parse("2001:db8:9999::1");
    flow.protocol = 6;
    RouteDecision decision =
        forwarder.route(*IpAddress::parse("2001:db8:abcd::1"), flow);
    LISP_CHECK_EQ(decision.kind, RouteKind::Forward);
    LISP_CHECK_EQ(decision.locator->rloc.to_string(), std::string("2001:db8:1::1"));

    LispHeader header = forwarder.build_header(decision);
    LISP_CHECK(header.v);
    LISP_CHECK_EQ(header.dest_map_version, static_cast<uint16_t>(9));
    LispHeader decoded = LispHeader::decode(header.bytes());
    LISP_CHECK_EQ(decoded.dest_map_version, static_cast<uint16_t>(9));
}

}  // namespace

void run_integration_tests() {
    RUN_TEST(test_negative_cache_hit_actions_end_to_end);
    RUN_TEST(test_more_specific_mapping_overrides_negative_end_to_end);
    RUN_TEST(test_primary_backup_priority_failover_end_to_end);
    RUN_TEST(test_weighted_sharing_precision_through_forwarder);
    RUN_TEST(test_map_version_wrap_header_triggers_smr);
    RUN_TEST(test_ipv6_forwarding_path);
}
