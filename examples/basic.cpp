#include "mldv2/mldv2.hpp"

#include <cstdlib>
#include <iostream>
#include <string>
#include <vector>

using namespace mldv2;

namespace {

Ipv6Address must_address(const std::string& text) {
    std::optional<Ipv6Address> address = Ipv6Address::from_string(text);
    if (!address.has_value()) {
        std::cerr << "invalid IPv6 address: " << text << '\n';
        std::exit(1);
    }
    return *address;
}

ReportMessage host_report(ReportRecordType type,
                          const Ipv6Address& group,
                          const std::vector<Ipv6Address>& sources) {
    ReportMessage report;
    ReportRecord record;
    record.type = type;
    record.group = group;
    record.sources = sources;
    report.records.push_back(record);
    return report;
}

void print_snapshot(const Mldv2Interface& router,
                    const Ipv6Address& group,
                    uint64_t now) {
    std::optional<GroupSnapshot> state = router.snapshot(group, now);
    if (!state.has_value()) {
        std::cout << "group " << group.to_string() << " absent\n";
        return;
    }

    std::cout << "group " << group.to_string() << " mode="
              << (state->mode == FilterMode::Include ? "INCLUDE" : "EXCLUDE") << '\n';
    for (const Ipv6Address& source : state->include_sources) {
        std::cout << "  include " << source.to_string() << '\n';
    }
    for (const SourceSnapshot& source : state->requested_sources) {
        std::cout << "  requested " << source.source.to_string()
                  << " remaining=" << source.remaining_ms << "ms\n";
    }
    for (const SourceSnapshot& source : state->excluded_sources) {
        std::cout << "  excluded " << source.source.to_string() << '\n';
    }
}

} // namespace

int main() {
    const Ipv6Address group = must_address("ff05::1");
    const Ipv6Address source_one = must_address("2001:db8::1");
    const Ipv6Address source_two = must_address("2001:db8::2");
    const Ipv6Address source_three = must_address("2001:db8::3");

    MldConfig config;
    config.mali_ms = 1000;
    config.last_listener_query_interval_ms = 100;
    config.last_listener_query_count = 2;
    Mldv2Interface router(config);

    PacketContext context;
    context.source = must_address("fe80::1");

    ReportResult first = router.handle_report(
        host_report(ReportRecordType::IsInclude, group, {source_one, source_two}),
        0, context);
    std::cout << "IS_IN accepted=" << first.accepted << '\n';
    print_snapshot(router, group, 0);

    ReportResult leave = router.handle_report(
        host_report(ReportRecordType::BlockOldSources, group, {source_two, source_three}),
        10, context);
    std::cout << "BLOCK generated " << leave.queries.size() << " immediate query\n";
    for (const OutgoingQuery& query : leave.queries) {
        std::cout << "  query attempt=" << query.attempt
                  << " sources=" << query.query.sources.size()
                  << " suppress=" << query.query.suppress_router_processing << '\n';
        std::vector<uint8_t> wire;
        if (encode_query(query.query, wire)) {
            QueryMessage decoded;
            decode_query(wire, decoded);
            std::cout << "  encoded " << wire.size() << " bytes; QQIC="
                      << static_cast<unsigned>(decoded.query_interval_code)
                      << " QQI=" << decoded.query_interval_seconds << "s\n";
        }
    }

    TickResult retries = router.advance(110);
    std::cout << "due retransmissions=" << retries.queries.size() << '\n';
    for (const OutgoingQuery& query : retries.queries) {
        std::cout << "  retry attempt=" << query.attempt
                  << " suppress=" << query.query.suppress_router_processing << '\n';
    }

    router.advance(1010);
    print_snapshot(router, group, 1010);
    return 0;
}
