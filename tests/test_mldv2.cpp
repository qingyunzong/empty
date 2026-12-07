#include "mldv2/mldv2.hpp"

#include <cstring>
#include <iostream>
#include <set>
#include <string>
#include <vector>

using namespace mldv2;

namespace {

int g_failures = 0;
int g_checks = 0;

#define CHECK(condition)                                                                      \
    do {                                                                                     \
        ++g_checks;                                                                          \
        if (!(condition)) {                                                                  \
            ++g_failures;                                                                    \
            std::cerr << "FAIL " << __FILE__ << ':' << __LINE__                              \
                      << " CHECK(" #condition ")\n";                                         \
        }                                                                                    \
    } while (0)

#define CHECK_EQ(actual, expected)                                                            \
    do {                                                                                     \
        auto check_actual = (actual);                                                        \
        auto check_expected = (expected);                                                    \
        ++g_checks;                                                                          \
        if (!(check_actual == check_expected)) {                                             \
            ++g_failures;                                                                    \
            std::cerr << "FAIL " << __FILE__ << ':' << __LINE__                              \
                      << " CHECK_EQ(" #actual ", " #expected ")\n";                           \
        }                                                                                    \
    } while (0)

Ipv6Address address(const std::string& text) {
    std::optional<Ipv6Address> parsed = Ipv6Address::from_string(text);
    CHECK(parsed.has_value());
    return parsed.value_or(Ipv6Address{});
}

bool same_set(const std::vector<Ipv6Address>& actual,
              const std::vector<Ipv6Address>& expected) {
    return std::set<Ipv6Address>(actual.begin(), actual.end()) ==
           std::set<Ipv6Address>(expected.begin(), expected.end());
}

std::vector<Ipv6Address> requested_addresses(const GroupSnapshot& snapshot) {
    std::vector<Ipv6Address> result;
    result.reserve(snapshot.requested_sources.size());
    for (const SourceSnapshot& source : snapshot.requested_sources) {
        result.push_back(source.source);
    }
    return result;
}

std::vector<Ipv6Address> excluded_addresses(const GroupSnapshot& snapshot) {
    std::vector<Ipv6Address> result;
    result.reserve(snapshot.excluded_sources.size());
    for (const SourceSnapshot& source : snapshot.excluded_sources) {
        result.push_back(source.source);
    }
    return result;
}

const SourceSnapshot* source_timer(const GroupSnapshot& snapshot,
                                const Ipv6Address& source) {
    for (const SourceSnapshot& timer : snapshot.source_timers) {
        if (timer.source == source) {
            return &timer;
        }
    }
    return nullptr;
}

MldConfig test_config() {
    MldConfig config;
    config.robustness_variable = 2;
    config.query_interval_seconds = 125;
    config.query_response_interval_ms = 10000;
    config.mali_ms = 1000;
    config.last_listener_query_interval_ms = 100;
    config.last_listener_query_count = 2;
    config.shorten_queried_timers = true;
    return config;
}

ReportMessage make_report(ReportRecordType type,
                          const Ipv6Address& group,
                          std::vector<Ipv6Address> sources = {}) {
    ReportMessage report;
    ReportRecord record;
    record.type = type;
    record.group = group;
    record.sources = std::move(sources);
    report.records.push_back(std::move(record));
    return report;
}

Mldv2Interface make_exclude_state(const Ipv6Address& group,
                                   const std::vector<Ipv6Address>& requested,
                                   const std::vector<Ipv6Address>& excluded) {
    Mldv2Interface router(test_config());
    router.handle_report(make_report(ReportRecordType::IsExclude, group, excluded), 0);
    router.handle_report(make_report(ReportRecordType::IsInclude, group, requested), 0);
    return router;
}

void test_address_and_qqic_decoding() {
    CHECK_EQ(decode_query_interval_code(125), 125U);
    CHECK_EQ(decode_query_interval_code(0x7f), 127U);
    CHECK_EQ(decode_query_interval_code(0x80), 128U);
    CHECK_EQ(decode_query_interval_code(0x81), 136U);
    CHECK_EQ(decode_query_interval_code(0x90), 256U);
    CHECK_EQ(decode_query_interval_code(0xff), 31744U);

    CHECK_EQ(decode_max_response_code(1000), 1000U);
    CHECK_EQ(decode_max_response_code(0x8000), 32768U);
    CHECK_EQ(decode_max_response_code(0x8100), 34816U);

    CHECK_EQ(encode_query_interval_seconds(125), static_cast<uint8_t>(125));
    CHECK_EQ(encode_query_interval_seconds(128), static_cast<uint8_t>(0x80));
    CHECK_EQ(encode_query_interval_seconds(136), static_cast<uint8_t>(0x81));
    CHECK_EQ(encode_query_interval_seconds(256), static_cast<uint8_t>(0x90));

    const Ipv6Address link_local = address("fe80::1");
    const Ipv6Address global = address("2001:db8::1");
    const Ipv6Address all_routers = address("ff02::16");
    const Ipv6Address compressed = address("2001:db8:0:0:0:0:0:1");

    CHECK(link_local.is_link_local());
    CHECK(is_mld_link_local_source(link_local));
    CHECK(!global.is_link_local());
    CHECK(all_routers.is_multicast());
    CHECK(all_routers.is_link_local_multicast());
    CHECK_EQ(compressed.to_string(), std::string("2001:db8::1"));
    CHECK(!Ipv6Address::from_string("not-an-ipv6-address").has_value());
    CHECK(!Ipv6Address::from_string("12345::1::2").has_value());
}

void test_query_codec_layout_and_checksum() {
    const Ipv6Address group = address("ff02::16");
    const Ipv6Address source = address("2001:db8::1");
    const Ipv6Address source_two = address("2001:db8::2");

    QueryMessage query;
    query.maximum_response_code = 1000;
    query.suppress_router_processing = true;
    query.robustness_variable = 2;
    query.query_interval_code = 125;
    query.group = group;
    query.sources = {source};

    std::vector<uint8_t> encoded;
    std::string error;
    CHECK(encode_query(query, encoded, 0, &error));
    if (!error.empty()) std::cerr << "encode error: " << error << '\n';
    CHECK_EQ(encoded.size(), 44U);

    std::vector<uint8_t> expected(44, 0);
    expected[0] = MLD_QUERY_TYPE;
    expected[4] = 0x03;
    expected[5] = 0xe8;
    std::memcpy(expected.data() + 8, group.bytes().data(), 16);
    expected[24] = 0x0a;
    expected[25] = 125;
    expected[26] = 0;
    expected[27] = 1;
    std::memcpy(expected.data() + 28, source.bytes().data(), 16);
    CHECK(encoded == expected);

    QueryMessage decoded;
    CHECK(decode_query(encoded, decoded));
    CHECK(decoded.suppress_router_processing);
    CHECK_EQ(static_cast<unsigned>(decoded.robustness_variable), 2U);
    CHECK_EQ(static_cast<unsigned>(decoded.query_interval_code), 125U);
    CHECK_EQ(decoded.max_response_delay_ms, 1000U);
    CHECK_EQ(decoded.query_interval_seconds, 125U);
    CHECK(decoded.group == group);
    CHECK_EQ(decoded.sources.size(), 1U);
    CHECK(decoded.sources[0] == source);

    query.sources = {source, source_two};
    std::vector<uint8_t> two_sources;
    CHECK(encode_query(query, two_sources));
    QueryMessage decoded_two;
    CHECK(decode_query(two_sources, decoded_two));
    CHECK_EQ(two_sources.size(), 60U);
    CHECK_EQ(decoded_two.sources.size(), 2U);
    CHECK(decoded_two.sources[0] == source);
    CHECK(decoded_two.sources[1] == source_two);

    std::vector<uint8_t> wrong_type = encoded;
    wrong_type[0] = 1;
    QueryMessage ignored;
    CHECK(!decode_query(wrong_type, ignored));

    std::vector<uint8_t> truncated(20, 0);
    CHECK(!decode_query(truncated, ignored));

    std::vector<uint8_t> bad_count = encoded;
    bad_count[27] = 2;
    CHECK(!decode_query(bad_count, ignored));

    const Ipv6Address router_source = address("fe80::1");
    const Ipv6Address router_destination = address("ff02::16");
    std::vector<uint8_t> with_checksum;
    CHECK(encode_query_icmpv6(query, router_source, router_destination, with_checksum));
    CHECK(verify_icmpv6_checksum(with_checksum, router_source, router_destination));
    with_checksum[20] ^= 0x01;
    CHECK(!verify_icmpv6_checksum(with_checksum, router_source, router_destination));
}

void test_report_codec_and_context() {
    const Ipv6Address group = address("ff05::1");
    const Ipv6Address source_one = address("2001:db8::1");
    const Ipv6Address source_two = address("2001:db8::2");
    const Ipv6Address source_three = address("2001:db8::3");

    ReportMessage report;
    ReportRecord include_record;
    include_record.type = ReportRecordType::IsInclude;
    include_record.group = group;
    include_record.sources = {source_one, source_two};
    include_record.auxiliary_data = {0xaa, 0xbb, 0xcc, 0xdd};

    ReportRecord block_record;
    block_record.type = ReportRecordType::BlockOldSources;
    block_record.group = group;
    block_record.sources = {source_three};

    report.records = {include_record, block_record};

    std::vector<uint8_t> encoded;
    std::string error;
    CHECK(encode_report(report, encoded, 0, &error));
    if (!error.empty()) std::cerr << "report encode error: " << error << '\n';
    CHECK_EQ(encoded.size(), 100U);
    CHECK_EQ(encoded[0], MLD_REPORT_TYPE);
    CHECK_EQ(encoded[6], 0U);
    CHECK_EQ(encoded[7], 2U);
    CHECK_EQ(encoded[8], static_cast<uint8_t>(ReportRecordType::IsInclude));
    CHECK_EQ(encoded[9], 1U);
    CHECK_EQ(encoded[10], 0U);
    CHECK_EQ(encoded[11], 2U);
    CHECK_EQ(encoded[60], 0xaa);
    CHECK_EQ(encoded[63], 0xdd);

    ReportMessage decoded;
    CHECK(decode_report(encoded, decoded));
    CHECK_EQ(decoded.records.size(), 2U);
    CHECK(decoded.records[0].type == ReportRecordType::IsInclude);
    CHECK(decoded.records[0].group == group);
    CHECK(same_set(decoded.records[0].sources, {source_one, source_two}));
    const std::vector<uint8_t> expected_auxiliary = {0xaa, 0xbb, 0xcc, 0xdd};
    CHECK(decoded.records[0].auxiliary_data == expected_auxiliary);
    CHECK(decoded.records[1].type == ReportRecordType::BlockOldSources);
    CHECK(same_set(decoded.records[1].sources, {source_three}));

    std::vector<uint8_t> bad_type = encoded;
    bad_type[8] = 9;
    ReportMessage ignored_report;
    CHECK(!decode_report(bad_type, ignored_report));

    std::vector<uint8_t> truncated(7, 0);
    CHECK(!decode_report(truncated, ignored_report));

    const Ipv6Address source = address("fe80::100");
    std::vector<uint8_t> with_checksum;
    CHECK(encode_report_icmpv6(report, source, group, with_checksum));
    CHECK(verify_icmpv6_checksum(with_checksum, source, group));

    PacketContext valid_context;
    valid_context.source = address("fe80::1");
    CHECK(valid_context.validate() == ReceptionProblem::None);

    PacketContext global_source;
    global_source.source = address("2001:db8::1");
    CHECK(global_source.validate() == ReceptionProblem::InvalidSourceAddress);

    PacketContext unspecified_source;
    unspecified_source.source = Ipv6Address{};
    unspecified_source.allow_unspecified_source = true;
    CHECK(unspecified_source.validate() == ReceptionProblem::None);

    PacketContext bad_hop_limit = valid_context;
    bad_hop_limit.hop_limit = 64;
    CHECK(bad_hop_limit.validate() == ReceptionProblem::BadHopLimit);

    PacketContext missing_alert = valid_context;
    missing_alert.router_alert_present = false;
    CHECK(missing_alert.validate() == ReceptionProblem::MissingRouterAlert);

    Mldv2Interface router(test_config());
    ReportResult rejected = router.handle_report(make_report(
        ReportRecordType::IsInclude, group, {source_one}), 0, global_source);
    CHECK(!rejected.accepted);
    CHECK(rejected.problem == ReceptionProblem::InvalidSourceAddress);
    CHECK(!router.snapshot(group, 0).has_value());
}

void test_twelve_transitions() {
    const Ipv6Address G = address("ff05::1");
    const Ipv6Address A1 = address("2001:db8::1");
    const Ipv6Address A2 = address("2001:db8::2");
    const Ipv6Address A3 = address("2001:db8::3");
    const Ipv6Address A4 = address("2001:db8::4");
    const Ipv6Address X1 = address("2001:db8::101");
    const Ipv6Address X2 = address("2001:db8::102");
    const Ipv6Address Y1 = address("2001:db8::201");
    const Ipv6Address Y2 = address("2001:db8::202");
    const Ipv6Address Z3 = address("2001:db8::303");

    {
        Mldv2Interface router(test_config());
        router.handle_report(make_report(ReportRecordType::IsInclude, G, {A1, A2}), 0);
        ReportResult result =
            router.handle_report(make_report(ReportRecordType::IsInclude, G, {A2, A3}), 0);
        std::optional<GroupSnapshot> snapshot = router.snapshot(G, 0);
        CHECK(snapshot.has_value());
        CHECK(snapshot->mode == FilterMode::Include);
        CHECK(same_set(snapshot->include_sources, {A1, A2, A3}));
        CHECK(result.queries.empty());
        CHECK_EQ(router.pending_retry_count(), 0U);
        CHECK_EQ(source_timer(*snapshot, A1)->remaining_ms, 1000U);
        CHECK_EQ(source_timer(*snapshot, A2)->remaining_ms, 1000U);
        CHECK_EQ(source_timer(*snapshot, A3)->remaining_ms, 1000U);
    }

    {
        Mldv2Interface router(test_config());
        router.handle_report(make_report(ReportRecordType::IsInclude, G, {A1, A2, A3}), 0);
        router.handle_report(
            make_report(ReportRecordType::IsExclude, G, {A2, A3, A4}), 0);
        std::optional<GroupSnapshot> snapshot = router.snapshot(G, 0);
        CHECK(snapshot.has_value());
        CHECK(snapshot->mode == FilterMode::Exclude);
        CHECK(same_set(requested_addresses(*snapshot), {A2, A3}));
        CHECK(same_set(excluded_addresses(*snapshot), {A4}));
        CHECK_EQ(snapshot->filter_remaining_ms, 1000U);
        CHECK_EQ(source_timer(*snapshot, A4)->remaining_ms, 0U);
        CHECK(source_timer(*snapshot, A2)->timer_running);
    }

    {
        Mldv2Interface router(test_config());
        router.handle_report(make_report(ReportRecordType::IsInclude, G, {A1, A2, A3}), 0);
        ReportResult result = router.handle_report(
            make_report(ReportRecordType::ChangeToInclude, G, {A2, A4}), 0);
        std::optional<GroupSnapshot> snapshot = router.snapshot(G, 0);
        CHECK(snapshot.has_value());
        CHECK(snapshot->mode == FilterMode::Include);
        CHECK(same_set(snapshot->include_sources, {A1, A2, A3, A4}));
        CHECK_EQ(result.queries.size(), 1U);
        CHECK(same_set(result.queries[0].query.sources, {A1, A3}));
        CHECK_EQ(result.queries[0].attempt, 1U);
        CHECK_EQ(result.queries[0].total_attempts, 2U);
        CHECK(!result.queries[0].query.suppress_router_processing);
        CHECK_EQ(router.pending_retry_count(), 1U);
        CHECK(router.pending_retries()[0].query.suppress_router_processing);
        CHECK_EQ(source_timer(*snapshot, A1)->remaining_ms, 200U);
        CHECK_EQ(source_timer(*snapshot, A3)->remaining_ms, 200U);
        CHECK_EQ(source_timer(*snapshot, A2)->remaining_ms, 1000U);

        TickResult at_100 = router.advance(100);
        CHECK_EQ(at_100.queries.size(), 1U);
        CHECK_EQ(at_100.queries[0].attempt, 2U);
        CHECK(at_100.queries[0].query.suppress_router_processing);
        CHECK(same_set(router.snapshot(G, 100)->include_sources, {A1, A2, A3, A4}));

        TickResult at_200 = router.advance(200);
        CHECK(at_200.queries.empty());
        CHECK(same_set(router.snapshot(G, 200)->include_sources, {A2, A4}));
    }

    {
        Mldv2Interface router(test_config());
        router.handle_report(make_report(ReportRecordType::IsInclude, G, {A1, A2, A3}), 0);
        ReportResult result = router.handle_report(
            make_report(ReportRecordType::ChangeToExclude, G, {A2, A3, A4}), 0);
        std::optional<GroupSnapshot> snapshot = router.snapshot(G, 0);
        CHECK(snapshot.has_value());
        CHECK(snapshot->mode == FilterMode::Exclude);
        CHECK(same_set(requested_addresses(*snapshot), {A2, A3}));
        CHECK(same_set(excluded_addresses(*snapshot), {A4}));
        CHECK_EQ(snapshot->filter_remaining_ms, 1000U);
        CHECK_EQ(result.queries.size(), 1U);
        CHECK(same_set(result.queries[0].query.sources, {A2, A3}));
        CHECK(!result.queries[0].query.suppress_router_processing);

        TickResult tick = router.advance(200);
        CHECK_EQ(tick.queries.size(), 1U);
        std::optional<GroupSnapshot> expired = router.snapshot(G, 200);
        CHECK(expired.has_value());
        CHECK(expired->mode == FilterMode::Exclude);
        CHECK(requested_addresses(*expired).empty());
        CHECK(same_set(excluded_addresses(*expired), {A2, A3, A4}));
    }

    {
        Mldv2Interface router(test_config());
        router.handle_report(make_report(ReportRecordType::IsInclude, G, {A1}), 0);
        ReportResult result =
            router.handle_report(make_report(ReportRecordType::AllowNewSources, G, {A1, A2}), 0);
        std::optional<GroupSnapshot> snapshot = router.snapshot(G, 0);
        CHECK(snapshot->mode == FilterMode::Include);
        CHECK(same_set(snapshot->include_sources, {A1, A2}));
        CHECK(result.queries.empty());
        CHECK_EQ(source_timer(*snapshot, A2)->remaining_ms, 1000U);
    }

    {
        Mldv2Interface router(test_config());
        router.handle_report(make_report(ReportRecordType::IsInclude, G, {A1, A2, A3}), 0);
        ReportResult result = router.handle_report(
            make_report(ReportRecordType::BlockOldSources, G, {A2, A3, A4}), 0);
        std::optional<GroupSnapshot> snapshot = router.snapshot(G, 0);
        CHECK(snapshot->mode == FilterMode::Include);
        CHECK(same_set(snapshot->include_sources, {A1, A2, A3}));
        CHECK_EQ(result.queries.size(), 1U);
        CHECK(same_set(result.queries[0].query.sources, {A2, A3}));
        CHECK_EQ(source_timer(*snapshot, A2)->remaining_ms, 200U);
        CHECK_EQ(source_timer(*snapshot, A1)->remaining_ms, 1000U);

        router.advance(200);
        CHECK(same_set(router.snapshot(G, 200)->include_sources, {A1}));
    }

    {
        Mldv2Interface router = make_exclude_state(G, {X1, X2}, {Y1, Y2});
        ReportResult result = router.handle_report(
            make_report(ReportRecordType::IsInclude, G, {X2, Y2, Z3}), 0);
        std::optional<GroupSnapshot> snapshot = router.snapshot(G, 0);
        CHECK(snapshot->mode == FilterMode::Exclude);
        CHECK(same_set(requested_addresses(*snapshot), {X1, X2, Y2, Z3}));
        CHECK(same_set(excluded_addresses(*snapshot), {Y1}));
        CHECK(result.queries.empty());
        CHECK_EQ(source_timer(*snapshot, Y2)->remaining_ms, 1000U);
        CHECK_EQ(snapshot->filter_remaining_ms, 1000U);
    }

    {
        Mldv2Interface router = make_exclude_state(G, {X1, X2}, {Y1, Y2});
        ReportResult result = router.handle_report(
            make_report(ReportRecordType::IsExclude, G, {X2, Y2, Z3}), 0);
        std::optional<GroupSnapshot> snapshot = router.snapshot(G, 0);
        CHECK(snapshot->mode == FilterMode::Exclude);
        CHECK(same_set(requested_addresses(*snapshot), {X2, Z3}));
        CHECK(same_set(excluded_addresses(*snapshot), {Y2}));
        CHECK(result.queries.empty());
        CHECK_EQ(source_timer(*snapshot, Z3)->remaining_ms, 1000U);
        CHECK_EQ(source_timer(*snapshot, Y2)->remaining_ms, 0U);
        CHECK_EQ(snapshot->filter_remaining_ms, 1000U);
    }

    {
        Mldv2Interface router = make_exclude_state(G, {X1, X2}, {Y1, Y2});
        ReportResult result = router.handle_report(
            make_report(ReportRecordType::ChangeToInclude, G, {X2, Z3}), 0);
        std::optional<GroupSnapshot> snapshot = router.snapshot(G, 0);
        CHECK(snapshot->mode == FilterMode::Exclude);
        CHECK(same_set(requested_addresses(*snapshot), {X1, X2, Z3}));
        CHECK(same_set(excluded_addresses(*snapshot), {Y1, Y2}));
        CHECK_EQ(result.queries.size(), 2U);

        const OutgoingQuery* source_query = nullptr;
        const OutgoingQuery* group_query = nullptr;
        for (const OutgoingQuery& query : result.queries) {
            if (query.query.sources.empty()) group_query = &query;
            else source_query = &query;
            CHECK_EQ(query.attempt, 1U);
            CHECK_EQ(query.total_attempts, 2U);
            CHECK(!query.query.suppress_router_processing);
        }
        CHECK(source_query != nullptr);
        CHECK(group_query != nullptr);
        CHECK(same_set(source_query->query.sources, {X1}));
        CHECK(group_query->query.group == G);
        CHECK_EQ(source_timer(*snapshot, X1)->remaining_ms, 200U);
        CHECK_EQ(snapshot->filter_remaining_ms, 200U);

        TickResult at_100 = router.advance(100);
        CHECK_EQ(at_100.queries.size(), 2U);
        for (const OutgoingQuery& query : at_100.queries) {
            CHECK_EQ(query.attempt, 2U);
            CHECK(query.query.suppress_router_processing);
        }

        TickResult at_200 = router.advance(200);
        CHECK(at_200.queries.empty());
        std::optional<GroupSnapshot> downgraded = router.snapshot(G, 200);
        CHECK(downgraded.has_value());
        CHECK(downgraded->mode == FilterMode::Include);
        CHECK(same_set(downgraded->include_sources, {X2, Z3}));
        bool saw_downgrade = false;
        for (const GroupEvent& event : at_200.events) {
            if (event.kind == GroupEventKind::ExcludeDowngradedToInclude) saw_downgrade = true;
        }
        CHECK(saw_downgrade);
    }

    {
        Mldv2Interface router = make_exclude_state(G, {X1, X2}, {Y1, Y2});
        ReportResult result = router.handle_report(
            make_report(ReportRecordType::ChangeToExclude, G, {X2, Y2, Z3}), 0);
        std::optional<GroupSnapshot> snapshot = router.snapshot(G, 0);
        CHECK(snapshot->mode == FilterMode::Exclude);
        CHECK(same_set(requested_addresses(*snapshot), {X2, Z3}));
        CHECK(same_set(excluded_addresses(*snapshot), {Y2}));
        CHECK_EQ(result.queries.size(), 1U);
        CHECK(same_set(result.queries[0].query.sources, {X2, Z3}));
        CHECK_EQ(snapshot->filter_remaining_ms, 1000U);

        router.advance(200);
        std::optional<GroupSnapshot> expired = router.snapshot(G, 200);
        CHECK(requested_addresses(*expired).empty());
        CHECK(same_set(excluded_addresses(*expired), {X2, Y2, Z3}));
    }

    {
        Mldv2Interface router = make_exclude_state(G, {X1, X2}, {Y1, Y2});
        ReportResult result = router.handle_report(
            make_report(ReportRecordType::AllowNewSources, G, {X2, Y2, Z3}), 0);
        std::optional<GroupSnapshot> snapshot = router.snapshot(G, 0);
        CHECK(snapshot->mode == FilterMode::Exclude);
        CHECK(same_set(requested_addresses(*snapshot), {X1, X2, Y2, Z3}));
        CHECK(same_set(excluded_addresses(*snapshot), {Y1}));
        CHECK(result.queries.empty());
    }

    {
        Mldv2Interface router = make_exclude_state(G, {X1, X2}, {Y1, Y2});
        ReportResult result = router.handle_report(
            make_report(ReportRecordType::BlockOldSources, G, {X2, Y2, Z3}), 0);
        std::optional<GroupSnapshot> snapshot = router.snapshot(G, 0);
        CHECK(snapshot->mode == FilterMode::Exclude);
        CHECK(same_set(requested_addresses(*snapshot), {X1, X2, Z3}));
        CHECK(same_set(excluded_addresses(*snapshot), {Y1, Y2}));
        CHECK_EQ(result.queries.size(), 1U);
        CHECK(same_set(result.queries[0].query.sources, {X2, Z3}));
        CHECK_EQ(source_timer(*snapshot, Z3)->remaining_ms, 200U);
        CHECK_EQ(source_timer(*snapshot, X1)->remaining_ms, 1000U);

        router.advance(200);
        std::optional<GroupSnapshot> aged = router.snapshot(G, 200);
        CHECK(same_set(requested_addresses(*aged), {X1}));
        CHECK(same_set(excluded_addresses(*aged), {Y1, Y2, X2, Z3}));
    }
}

void test_exclude_group_timer_downgrade_and_deletion() {
    const Ipv6Address G = address("ff05::2");
    const Ipv6Address excluded = address("2001:db8::201");
    const Ipv6Address requested_one = address("2001:db8::101");
    const Ipv6Address requested_two = address("2001:db8::102");

    {
        Mldv2Interface router(test_config());
        router.handle_report(make_report(ReportRecordType::IsExclude, G, {excluded}), 0);
        router.handle_report(
            make_report(ReportRecordType::IsInclude, G, {requested_one, requested_two}), 100);

        std::optional<GroupSnapshot> before = router.snapshot(G, 100);
        CHECK(before->mode == FilterMode::Exclude);
        CHECK_EQ(requested_addresses(*before).size(), 2U);
        CHECK_EQ(before->filter_remaining_ms, 900U);

        TickResult expiry = router.advance(1000);
        bool downgraded = false;
        for (const GroupEvent& event : expiry.events) {
            if (event.kind == GroupEventKind::ExcludeDowngradedToInclude) downgraded = true;
        }
        CHECK(downgraded);

        std::optional<GroupSnapshot> after = router.snapshot(G, 1000);
        CHECK(after.has_value());
        CHECK(after->mode == FilterMode::Include);
        CHECK(same_set(after->include_sources, {requested_one, requested_two}));

        router.advance(1100);
        CHECK(!router.snapshot(G, 1100).has_value());
    }

    {
        Mldv2Interface router(test_config());
        router.handle_report(make_report(ReportRecordType::IsExclude, G, {excluded}), 0);
        TickResult expiry = router.advance(1000);
        bool deleted = false;
        for (const GroupEvent& event : expiry.events) {
            if (event.kind == GroupEventKind::GroupDeleted) deleted = true;
        }
        CHECK(deleted);
        CHECK(!router.snapshot(G, 1000).has_value());
    }
}

void test_llqc_llqi_queue_and_s_flag() {
    const Ipv6Address G = address("ff05::3");
    const Ipv6Address S1 = address("2001:db8::1");
    const Ipv6Address S2 = address("2001:db8::2");

    MldConfig config = test_config();
    config.mali_ms = 10000;
    config.last_listener_query_interval_ms = 100;
    config.last_listener_query_count = 3;

    Mldv2Interface router(config);
    router.handle_report(make_report(ReportRecordType::IsInclude, G, {S1, S2}), 0);
    ReportResult result =
        router.handle_report(make_report(ReportRecordType::BlockOldSources, G, {S1}), 0);

    CHECK_EQ(result.queries.size(), 1U);
    const OutgoingQuery& first = result.queries[0];
    CHECK_EQ(first.attempt, 1U);
    CHECK_EQ(first.total_attempts, 3U);
    CHECK_EQ(first.due_at_ms, 0U);
    CHECK(!first.query.suppress_router_processing);
    CHECK_EQ(static_cast<unsigned>(first.query.robustness_variable), 2U);
    CHECK_EQ(static_cast<unsigned>(first.query.query_interval_code), 125U);

    CHECK_EQ(router.pending_retry_count(), 2U);
    const std::vector<OutgoingQuery> queued = router.pending_retries();
    CHECK_EQ(queued[0].attempt, 2U);
    CHECK_EQ(queued[0].due_at_ms, 100U);
    CHECK(queued[0].query.suppress_router_processing);
    CHECK_EQ(queued[1].attempt, 3U);
    CHECK_EQ(queued[1].due_at_ms, 200U);
    CHECK(queued[1].query.suppress_router_processing);

    CHECK(router.advance(99).queries.empty());
    TickResult at_100 = router.advance(100);
    CHECK_EQ(at_100.queries.size(), 1U);
    CHECK_EQ(at_100.queries[0].attempt, 2U);
    CHECK(at_100.queries[0].query.suppress_router_processing);

    CHECK(router.advance(199).queries.empty());
    TickResult at_200 = router.advance(200);
    CHECK_EQ(at_200.queries.size(), 1U);
    CHECK_EQ(at_200.queries[0].attempt, 3U);
    CHECK(at_200.queries[0].query.suppress_router_processing);
    CHECK_EQ(router.pending_retry_count(), 0U);

    std::vector<uint8_t> encoded_retry;
    CHECK(encode_query(at_200.queries[0].query, encoded_retry));
    QueryMessage decoded_retry;
    CHECK(decode_query(encoded_retry, decoded_retry));
    CHECK(decoded_retry.suppress_router_processing);
    CHECK((encoded_retry[24] & 0x08U) != 0);
    CHECK_EQ(encoded_retry[24], 0x0aU);

    const Ipv6Address Y = address("2001:db8::201");
    const Ipv6Address W = address("2001:db8::101");
    MldConfig inbound_config = test_config();
    inbound_config.mali_ms = 10000;

    {
        Mldv2Interface suppressed_router(inbound_config);
        suppressed_router.handle_report(make_report(ReportRecordType::IsExclude, G, {Y}), 0);
        suppressed_router.handle_report(make_report(ReportRecordType::IsInclude, G, {W}), 0);

        QueryMessage query;
        query.maximum_response_code = 1000;
        query.suppress_router_processing = true;
        query.robustness_variable = 2;
        query.query_interval_code = 125;
        query.group = G;
        query.sources = {W};

        QueryReceptionResult reception = suppressed_router.handle_query(query, 1000);
        CHECK(reception.accepted);
        CHECK(reception.timer_suppressed_by_s_flag);
        CHECK_EQ(reception.timers_lowered, 0U);
        std::optional<GroupSnapshot> snapshot = suppressed_router.snapshot(G, 1000);
        CHECK_EQ(source_timer(*snapshot, W)->remaining_ms, 9000U);
        CHECK_EQ(snapshot->filter_remaining_ms, 9000U);
        CHECK_EQ(suppressed_router.negotiated_robustness_variable(), 2U);
        CHECK_EQ(suppressed_router.negotiated_query_interval_seconds(), 125U);
    }

    {
        Mldv2Interface normal_router(inbound_config);
        normal_router.handle_report(make_report(ReportRecordType::IsExclude, G, {Y}), 0);
        normal_router.handle_report(make_report(ReportRecordType::IsInclude, G, {W}), 0);

        QueryMessage query;
        query.maximum_response_code = 1000;
        query.suppress_router_processing = false;
        query.robustness_variable = 2;
        query.query_interval_code = 125;
        query.group = G;
        query.sources = {W};

        QueryReceptionResult reception = normal_router.handle_query(query, 1000);
        CHECK(!reception.timer_suppressed_by_s_flag);
        CHECK_EQ(reception.timers_lowered, 1U);
        std::optional<GroupSnapshot> snapshot = normal_router.snapshot(G, 1000);
        CHECK_EQ(source_timer(*snapshot, W)->remaining_ms, 200U);
    }

    {
        Mldv2Interface group_query_router(inbound_config);
        group_query_router.handle_report(make_report(ReportRecordType::IsExclude, G, {Y}), 0);
        group_query_router.handle_report(make_report(ReportRecordType::IsInclude, G, {W}), 0);

        QueryMessage group_query;
        group_query.maximum_response_code = 1000;
        group_query.suppress_router_processing = false;
        group_query.robustness_variable = 2;
        group_query.query_interval_code = 125;
        group_query.group = G;

        QueryReceptionResult reception = group_query_router.handle_query(group_query, 1000);
        CHECK_EQ(reception.timers_lowered, 1U);
        std::optional<GroupSnapshot> snapshot = group_query_router.snapshot(G, 1000);
        CHECK_EQ(snapshot->filter_remaining_ms, 200U);
    }
}

void test_multihost_cross_subscriptions() {
    MldConfig config;
    config.mali_ms = 100000;
    config.last_listener_query_interval_ms = 100;
    config.last_listener_query_count = 2;

    const Ipv6Address G = address("ff05::10");
    const Ipv6Address S1 = address("2001:db8::1");
    const Ipv6Address S2 = address("2001:db8::2");
    const Ipv6Address S3 = address("2001:db8::3");
    const Ipv6Address S4 = address("2001:db8::4");
    const Ipv6Address S5 = address("2001:db8::5");
    const Ipv6Address S6 = address("2001:db8::6");

    Mldv2Interface router(config);

    router.handle_report(make_report(ReportRecordType::IsInclude, G, {S1, S2}), 0);
    router.handle_report(make_report(ReportRecordType::IsExclude, G, {S2, S3}), 10);

    std::optional<GroupSnapshot> after_exclude = router.snapshot(G, 10);
    CHECK(after_exclude->mode == FilterMode::Exclude);
    CHECK(same_set(requested_addresses(*after_exclude), {S2}));
    CHECK(same_set(excluded_addresses(*after_exclude), {S3}));
    CHECK(router.forwards(G, S2, 10));
    CHECK(!router.forwards(G, S3, 10));
    CHECK(router.forwards(G, S1, 10));

    router.handle_report(make_report(ReportRecordType::IsInclude, G, {S1, S2}), 20);
    std::optional<GroupSnapshot> after_host_a_refresh = router.snapshot(G, 20);
    CHECK(same_set(requested_addresses(*after_host_a_refresh), {S1, S2}));
    CHECK(same_set(excluded_addresses(*after_host_a_refresh), {S3}));

    router.handle_report(make_report(ReportRecordType::IsInclude, G, {S3, S4}), 30);
    std::optional<GroupSnapshot> after_host_c = router.snapshot(G, 30);
    CHECK(after_host_c->mode == FilterMode::Exclude);
    CHECK(same_set(requested_addresses(*after_host_c), {S1, S2, S3, S4}));
    CHECK(excluded_addresses(*after_host_c).empty());
    for (const Ipv6Address& source : {S1, S2, S3, S4}) {
        CHECK(router.forwards(G, source, 30));
    }
    CHECK(router.forwards(G, S5, 30));

    PacketContext link_local_context;
    link_local_context.source = address("fe80::1");
    ReportResult contextual = router.handle_report(
        make_report(ReportRecordType::IsInclude, G, {S6}), 40, link_local_context);
    CHECK(contextual.accepted);
    CHECK(router.snapshot(G, 40).has_value());

    PacketContext off_link_context;
    off_link_context.source = address("2001:db8::9");
    ReportResult rejected = router.handle_report(
        make_report(ReportRecordType::IsInclude, G, {S5}), 41, off_link_context);
    CHECK(!rejected.accepted);
    CHECK(rejected.problem == ReceptionProblem::InvalidSourceAddress);
}

} // namespace

int main() {
    test_address_and_qqic_decoding();
    test_query_codec_layout_and_checksum();
    test_report_codec_and_context();
    test_twelve_transitions();
    test_exclude_group_timer_downgrade_and_deletion();
    test_llqc_llqi_queue_and_s_flag();
    test_multihost_cross_subscriptions();

    std::cout << "MLDv2 tests: " << g_checks << " checks, " << g_failures
              << " failures\n";
    if (g_failures != 0) {
        return 1;
    }
    std::cout << "All MLDv2 acceptance tests passed\n";
    return 0;
}
