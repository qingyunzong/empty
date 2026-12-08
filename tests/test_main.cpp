#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "autopath/dns.hpp"
#include "autopath/engine.hpp"
#include "autopath/ip.hpp"
#include "autopath/registry.hpp"
#include "autopath/zone.hpp"

namespace {

namespace dns = autopath::dns;

int failures = 0;

void check(bool condition, const char* expression, int line) {
    if (!condition) {
        std::cerr << "FAIL line " << line << ": " << expression << '\n';
        ++failures;
    }
}

#define CHECK(expr) check((expr), #expr, __LINE__)

using autopath::dns::Record;
using autopath::dns::Rcode;
using autopath::dns::TypeA;
using autopath::dns::TypeAAAA;
using autopath::dns::TypeCNAME;
using autopath::dns::TypeSRV;

std::string ipv4_text(const Record& record) {
    return std::to_string(record.ipv4[0]) + "." + std::to_string(record.ipv4[1]) +
           "." + std::to_string(record.ipv4[2]) + "." +
           std::to_string(record.ipv4[3]);
}

const Record* first_of_type(const std::vector<Record>& records, std::uint16_t type) {
    for (const Record& record : records) {
        if (record.type == type) {
            return &record;
        }
    }
    return nullptr;
}

const Record* cname_link(const std::vector<Record>& records, const std::string& owner) {
    for (const Record& record : records) {
        if (record.type == TypeCNAME &&
            dns::canonicalize(record.name) == dns::canonicalize(owner)) {
            return &record;
        }
    }
    return nullptr;
}

bool get_response(const autopath::HandleResult& result, dns::ParsedMessage& message,
                  int line) {
    if (!result.responded()) {
        std::cerr << "FAIL line " << line << ": expected a response\n";
        ++failures;
        return false;
    }
    const auto parsed = dns::parse_message(result.response);
    if (!parsed.ok) {
        std::cerr << "FAIL line " << line << ": response parse error "
                  << dns::to_string(parsed.error) << '\n';
        ++failures;
        return false;
    }
    message = parsed.message;
    return true;
}

#define GET_RESPONSE(result, message) get_response((result), (message), __LINE__)

std::vector<std::uint8_t> header_only(std::uint16_t id, std::uint16_t flags,
                                      std::uint16_t qd, std::uint16_t an,
                                      std::uint16_t ns, std::uint16_t ar) {
    std::vector<std::uint8_t> out;
    auto put16 = [&](std::uint16_t value) {
        out.push_back(static_cast<std::uint8_t>(value >> 8));
        out.push_back(static_cast<std::uint8_t>(value & 0xff));
    };
    put16(id);
    put16(flags);
    put16(qd);
    put16(an);
    put16(ns);
    put16(ar);
    return out;
}

void raw_name(std::vector<std::uint8_t>& out, const std::string& name) {
    std::size_t start = 0;
    while (true) {
        const std::size_t dot = name.find('.', start);
        const std::string label =
            dot == std::string::npos ? name.substr(start) : name.substr(start, dot - start);
        out.push_back(static_cast<std::uint8_t>(label.size()));
        out.insert(out.end(), label.begin(), label.end());
        if (dot == std::string::npos) {
            break;
        }
        start = dot + 1;
    }
    out.push_back(0);
}

std::vector<std::uint8_t> raw_query_name(const std::string& name, std::uint16_t id,
                                         std::uint16_t flags) {
    std::vector<std::uint8_t> out = header_only(id, flags, 1, 0, 0, 0);
    raw_name(out, name);
    out.push_back(0);
    out.push_back(1); // A
    out.push_back(0);
    out.push_back(1); // IN
    return out;
}

std::string long_name(std::size_t total) {
    std::string out;
    while (out.size() < total) {
        const std::size_t separator = out.empty() ? 0 : 1;
        if (total - out.size() <= separator) {
            break;
        }
        const std::size_t length =
            std::min<std::size_t>(63, total - out.size() - separator);
        if (!out.empty()) {
            out.push_back('.');
        }
        out.append(length, 'a');
    }
    return out;
}

struct HopResult {
    Rcode rcode = Rcode::NxDomain;
    std::vector<Record> answers;
    std::size_t queries = 0;
};

HopResult resolve_one(const autopath::ZoneStore& zones,
                      const autopath::UpstreamResolver& upstream,
                      const std::string& name, std::uint16_t type) {
    HopResult result;
    ++result.queries;
    if (zones.is_authoritative_for(name)) {
        const autopath::ZoneLookupResult zone = zones.lookup(name, type);
        result.rcode = zone.rcode;
        result.answers = zone.answers;
        if (zone.external_target) {
            autopath::UpstreamAnswer tail;
            if (upstream) {
                tail = upstream(*zone.external_target, type, dns::ClassIN);
            }
            result.rcode = tail.rcode;
            result.answers.insert(result.answers.end(), tail.answers.begin(),
                                  tail.answers.end());
        }
    } else {
        autopath::UpstreamAnswer tail;
        if (upstream) {
            tail = upstream(name, type, dns::ClassIN);
        }
        result.rcode = tail.rcode;
        result.answers = std::move(tail.answers);
    }
    return result;
}

HopResult hop_by_hop(const autopath::ZoneStore& zones,
                     const autopath::UpstreamResolver& upstream,
                     const std::string& base, std::uint16_t type,
                     const autopath::SearchConfig& config) {
    HopResult result;
    const std::vector<std::string> sequence =
        autopath::build_search_candidates(base, config);
    for (const std::string& candidate : sequence) {
        HopResult one = resolve_one(zones, upstream, candidate, type);
        result.queries += one.queries;
        if (one.rcode != Rcode::NxDomain) {
            result.rcode = one.rcode;
            result.answers = std::move(one.answers);
            return result;
        }
    }
    result.rcode = Rcode::NxDomain;
    return result;
}

void add_standard_records(autopath::ZoneStore& zones) {
    zones.add_record(Record::a("web.ns.svc.cluster.local", "10.0.0.1"));
    zones.add_record(Record::a("later.svc.cluster.local", "10.0.0.4"));
    zones.add_record(Record::a("v6.ns.svc.cluster.local", "10.0.0.6"));
    zones.add_record(Record::aaaa("v6.ns.svc.cluster.local", "2001:db8::1"));
    zones.add_record(Record::aaaa("v6svc.svc.cluster.local", "2001:db8::9"));
    zones.add_record(Record::srv("_http._tcp.ns.svc.cluster.local", 1, 2, 8080,
                                 "web.ns.svc.cluster.local"));
    zones.add_record(Record::cname("alias.ns.svc.cluster.local",
                                   "web.ns.svc.cluster.local"));
    zones.add_record(Record::cname("loop-a.ns.svc.cluster.local",
                                   "loop-b.ns.svc.cluster.local"));
    zones.add_record(Record::cname("loop-b.ns.svc.cluster.local",
                                   "loop-a.ns.svc.cluster.local"));
}

autopath::SearchConfig standard_config(unsigned ndots = 5) {
    autopath::SearchConfig config;
    config.search_domains = {
        "ns.svc.cluster.local",
        "svc.cluster.local",
        "cluster.local",
        "",
    };
    config.ndots = ndots;
    return config;
}

// ---------------------------------------------------------------------------
// DNS wire tests

void test_wire_roundtrip() {
    const auto packet = dns::encode_query(0x1234, "WEB.EXAMPLE.COM", TypeA);
    const auto parsed = dns::parse_query(packet);
    CHECK(parsed.ok);
    CHECK(parsed.query.header.id == 0x1234);
    CHECK(parsed.query.question.name == "WEB.EXAMPLE.COM");
    CHECK(parsed.query.question.canonical == "web.example.com");
    CHECK(parsed.query.question.qtype == TypeA);
}

void test_wire_response_roundtrip() {
    const dns::Query query = dns::parse_query(
        dns::encode_query(0xbeef, "q.example.com", TypeA, dns::ClassIN,
                          dns::FlagRD | dns::FlagCD)).query;
    const std::vector<Record> answers = {
        Record::cname("q.example.com", "target.example.com"),
        Record::aaaa("target.example.com", "2001:db8::5"),
    };
    const auto packet = dns::encode_response(query, Rcode::NoError, answers, false, true);
    const auto parsed = dns::parse_message(packet);
    CHECK(parsed.ok);
    CHECK(parsed.message.header.id == 0xbeef);
    CHECK((parsed.message.header.flags & dns::FlagQR) != 0);
    CHECK((parsed.message.header.flags & dns::FlagRD) != 0);
    CHECK((parsed.message.header.flags & dns::FlagCD) != 0);
    CHECK(parsed.message.questions.size() == 1);
    CHECK(parsed.message.answers.size() == 2);
    CHECK(parsed.message.answers[0].type == TypeCNAME);
    CHECK(parsed.message.answers[1].type == TypeAAAA);
}

void test_wire_compression_pointer() {
    // Header + question + an answer whose owner is a pointer to offset 12.
    std::vector<std::uint8_t> packet = header_only(7, 0x8180, 1, 1, 0, 0);
    raw_name(packet, "abc.example");
    packet.push_back(0);
    packet.push_back(1); // A
    packet.push_back(0);
    packet.push_back(1); // IN
    packet.push_back(0xc0);
    packet.push_back(0x0c);
    packet.push_back(0);
    packet.push_back(1);
    packet.push_back(0);
    packet.push_back(1);
    packet.push_back(0);
    packet.push_back(0);
    packet.push_back(0);
    packet.push_back(30);
    packet.push_back(0);
    packet.push_back(4);
    packet.push_back(10);
    packet.push_back(0);
    packet.push_back(0);
    packet.push_back(7);

    const auto parsed = dns::parse_message(packet);
    CHECK(parsed.ok);
    CHECK(parsed.message.answers.size() == 1);
    CHECK(parsed.message.answers[0].name == "abc.example");
    CHECK(ipv4_text(parsed.message.answers[0]) == "10.0.0.7");
}

void test_wire_length_limits() {
    const std::string name253 = long_name(253);
    const auto packet253 = dns::encode_query(1, name253, TypeA);
    const auto parsed253 = dns::parse_query(packet253);
    CHECK(parsed253.ok);
    CHECK(dns::valid_name(name253));
    CHECK(dns::valid_name(long_name(253)));
    CHECK(!dns::valid_name(long_name(254)));
    CHECK(!dns::valid_name(std::string(254, 'x')));

    const auto parsed254 = dns::parse_query(raw_query_name(long_name(254), 2, dns::FlagRD));
    CHECK(!parsed254.ok);
    CHECK(parsed254.error == dns::ParseError::NameTooLong);

    const std::string label64 = std::string(64, 'a');
    const auto packet64 = dns::parse_query(raw_query_name(label64, 3, dns::FlagRD));
    CHECK(!packet64.ok);
    CHECK(packet64.error == dns::ParseError::LabelTooLong);
    CHECK(!packet64.ok);
}

void test_wire_malformed() {
    const auto short_packet = std::vector<std::uint8_t>(5, 0);
    CHECK(dns::parse_query(short_packet).error == dns::ParseError::TooShort);

    std::vector<std::uint8_t> qr = dns::encode_query(1, "a.example", TypeA);
    qr[2] = 0x80;
    const auto qr_result = dns::parse_query(qr);
    CHECK(!qr_result.ok);
    CHECK(qr_result.error == dns::ParseError::NotQuery);

    std::vector<std::uint8_t> opcode = dns::encode_query(1, "a.example", TypeA);
    opcode[2] = 0x08;
    const auto opcode_result = dns::parse_query(opcode);
    CHECK(!opcode_result.ok);
    CHECK(opcode_result.error == dns::ParseError::BadOpcode);

    const auto zero_questions = dns::parse_query(header_only(1, dns::FlagRD, 0, 0, 0, 0));
    CHECK(!zero_questions.ok);
    CHECK(zero_questions.error == dns::ParseError::BadQuestionCount);

    std::vector<std::uint8_t> z_flag = dns::encode_query(1, "a.example", TypeA);
    z_flag[2] = 0x01;
    z_flag[3] = 0x40; // Z bit must be zero in a standard query.
    const auto z_result = dns::parse_query(z_flag);
    CHECK(!z_result.ok);
    CHECK(z_result.error == dns::ParseError::BadFlags);

    // Question name pointer pointing at itself.
    std::vector<std::uint8_t> self_pointer = header_only(1, dns::FlagRD, 1, 0, 0, 0);
    self_pointer.push_back(0xc0);
    self_pointer.push_back(0x0c);
    self_pointer.push_back(0);
    self_pointer.push_back(1);
    self_pointer.push_back(0);
    self_pointer.push_back(1);
    const auto self_result = dns::parse_query(self_pointer);
    CHECK(!self_result.ok);
    CHECK(self_result.error == dns::ParseError::BadPointer);

    // Forward pointer (also rejected as a non-backward compression pointer).
    std::vector<std::uint8_t> forward = header_only(1, dns::FlagRD, 1, 0, 0, 0);
    forward.push_back(0xc0);
    forward.push_back(0x0e);
    forward.push_back(0xc0);
    forward.push_back(0x0c);
    forward.push_back(0);
    forward.push_back(1);
    forward.push_back(0);
    forward.push_back(1);
    CHECK(dns::parse_query(forward).error == dns::ParseError::BadPointer);

    std::vector<std::uint8_t> reserved = header_only(1, dns::FlagRD, 1, 0, 0, 0);
    reserved.push_back(0x80);
    reserved.push_back(0);
    reserved.push_back(1);
    reserved.push_back(0);
    reserved.push_back(1);
    CHECK(dns::parse_query(reserved).error == dns::ParseError::ReservedLabel);

    std::vector<std::uint8_t> trailing = dns::encode_query(1, "a.example", TypeA);
    trailing.push_back(0xff);
    CHECK(dns::parse_query(trailing).error == dns::ParseError::TrailingData);

    std::vector<std::uint8_t> truncated = header_only(1, dns::FlagRD, 1, 0, 0, 0);
    CHECK(dns::parse_query(truncated).error == dns::ParseError::Truncated);
}

void test_wire_edns_query() {
    std::vector<std::uint8_t> packet = dns::encode_query(5, "a.example", TypeA);
    packet[10] = 0;
    packet[11] = 1; // ARCOUNT = 1
    packet.push_back(0); // root owner
    packet.push_back(0);
    packet.push_back(41); // OPT
    packet.push_back(0x10);
    packet.push_back(0x00); // UDP size 4096
    packet.push_back(0);
    packet.push_back(0);
    packet.push_back(0);
    packet.push_back(0);
    packet.push_back(0);
    packet.push_back(0); // RDLENGTH 0
    const auto parsed = dns::parse_query(packet);
    CHECK(parsed.ok);
    CHECK(parsed.query.header.arcount == 1);
}

// ---------------------------------------------------------------------------
// IP and search-path registry

void test_ip_and_registry() {
    const auto ip = autopath::IpAddress::parse("10.1.2.3");
    CHECK(ip.has_value());
    CHECK(!ip->is_v6);
    CHECK(ip->to_string() == "10.1.2.3");
    CHECK(!autopath::IpAddress::parse("999.1.1.1").has_value());
    CHECK(!autopath::IpAddress::parse("10.1.2").has_value());

    const auto v6 = autopath::IpAddress::parse("FD00:0:0:0:0:0:0:1");
    CHECK(v6.has_value());
    CHECK(v6->is_v6);
    CHECK(v6->to_string() == "fd00::1");
    CHECK(*v6 == *autopath::IpAddress::parse("fd00::1"));

    autopath::SearchPathRegistry registry;
    CHECK(registry.set("10.1.2.3", standard_config()));
    CHECK(registry.set("fd00::1", standard_config()));
    CHECK(registry.find("010.001.002.003").has_value());
    CHECK(registry.find("fd00::1").has_value());
    CHECK(!registry.find("10.1.2.4").has_value());
    CHECK(registry.find("10.1.2.3")->search_domains.front() ==
          "ns.svc.cluster.local");
    CHECK(registry.find("10.1.2.3")->ndots == 5);

    autopath::SearchPathRegistry bad;
    CHECK(!bad.set("not-an-ip", standard_config()));

    autopath::SearchConfig invalid;
    invalid.search_domains = {std::string(260, 'x')};
    bool threw = false;
    try {
        autopath::normalize_search_config(invalid);
    } catch (const std::invalid_argument&) {
        threw = true;
    }
    CHECK(threw);
}

void test_search_candidate_order() {
    const auto config = standard_config();

    const auto web = autopath::build_search_candidates("web", config);
    CHECK(web.size() == 4);
    CHECK(web[0] == "web.ns.svc.cluster.local");
    CHECK(web[1] == "web.svc.cluster.local");
    CHECK(web[2] == "web.cluster.local");
    CHECK(web[3] == "web");

    const auto external = autopath::build_search_candidates("api.example.com", config);
    CHECK(external.size() == 4);
    CHECK(external[0] == "api.example.com.ns.svc.cluster.local");
    CHECK(external[3] == "api.example.com");

    const auto ndots2 = autopath::build_search_candidates("a.b.example", standard_config(2));
    CHECK(ndots2.size() == 4);
    CHECK(ndots2[0] == "a.b.example");
    CHECK(ndots2[1] == "a.b.example.ns.svc.cluster.local");
    CHECK(ndots2[3] == "a.b.example.cluster.local");

    autopath::SearchConfig no_root;
    no_root.search_domains = {"ns.svc.cluster.local", "svc.cluster.local"};
    no_root.ndots = 5;
    const auto appended = autopath::build_search_candidates("web", no_root);
    CHECK(appended.size() == 3);
    CHECK(appended.back() == "web");

    autopath::SearchConfig duplicate;
    duplicate.search_domains = {"ns.svc.cluster.local", "NS.SVC.CLUSTER.LOCAL."};
    duplicate.ndots = 5;
    const auto deduped = autopath::build_search_candidates("web", duplicate);
    CHECK(deduped.size() == 2);
    CHECK(autopath::build_search_candidates(long_name(254), duplicate).empty());
}

// ---------------------------------------------------------------------------
// Zone store

void test_zone_positive_and_nodata() {
    autopath::ZoneStore zones(std::vector<std::string>{"ns.svc.cluster.local",
                                                       "cluster.local"});
    add_standard_records(zones);

    const auto a = zones.lookup("WEB.NS.SVC.CLUSTER.LOCAL", TypeA);
    CHECK(a.authoritative);
    CHECK(a.rcode == Rcode::NoError);
    CHECK(a.positive);
    CHECK(a.answers.size() == 1);
    CHECK(ipv4_text(a.answers[0]) == "10.0.0.1");
    CHECK(a.answers[0].name == "web.ns.svc.cluster.local");

    zones.add_record(Record::aaaa("aaaa-only.ns.svc.cluster.local", "2001:db8::2"));
    const auto nodata = zones.lookup("aaaa-only.ns.svc.cluster.local", TypeA);
    CHECK(nodata.rcode == Rcode::NoError);
    CHECK(nodata.authoritative);
    CHECK(!nodata.positive);
    CHECK(nodata.answers.empty());

    const auto nx = zones.lookup("missing.ns.svc.cluster.local", TypeA);
    CHECK(nx.rcode == Rcode::NxDomain);
    CHECK(nx.authoritative);

    const auto outside = zones.lookup("anything.example.com", TypeA);
    CHECK(!outside.authoritative);
}

void test_zone_cname_and_chain() {
    autopath::ZoneStore zones(std::vector<std::string>{"cluster.local"});
    add_standard_records(zones);

    const auto alias = zones.lookup("alias.ns.svc.cluster.local", TypeA);
    CHECK(alias.rcode == Rcode::NoError);
    CHECK(alias.positive);
    CHECK(alias.answers.size() == 2);
    CHECK(alias.answers[0].type == TypeCNAME);
    CHECK(alias.answers[0].target == "web.ns.svc.cluster.local");
    CHECK(alias.answers[1].type == TypeA);

    const auto cname = zones.lookup("alias.ns.svc.cluster.local", TypeCNAME);
    CHECK(cname.rcode == Rcode::NoError);
    CHECK(cname.positive);
    CHECK(cname.answers.size() == 1);
    CHECK(cname.answers[0].type == TypeCNAME);
}

void test_zone_wildcards() {
    autopath::ZoneStore zones(std::vector<std::string>{"cluster.local"});
    zones.add_record(Record::a("*.ns.svc.cluster.local", "10.9.9.9"));

    const auto direct = zones.lookup("anything.ns.svc.cluster.local", TypeA);
    CHECK(direct.positive);
    CHECK(direct.answers.size() == 1);
    CHECK(direct.answers[0].name == "anything.ns.svc.cluster.local");
    CHECK(ipv4_text(direct.answers[0]) == "10.9.9.9");

    const auto deep = zones.lookup("foo.bar.ns.svc.cluster.local", TypeA);
    CHECK(deep.positive);
    CHECK(deep.answers[0].name == "foo.bar.ns.svc.cluster.local");

    // The wildcard's parent is an empty non-terminal, so the apex itself is
    // NODATA rather than a wildcard match.
    const auto parent = zones.lookup("ns.svc.cluster.local", TypeA);
    CHECK(parent.rcode == Rcode::NoError);
    CHECK(!parent.positive);
    CHECK(parent.answers.empty());

    bool threw = false;
    try {
        zones.add_record(Record::a("bad.*.ns.svc.cluster.local", "10.0.0.1"));
    } catch (const std::invalid_argument&) {
        threw = true;
    }
    CHECK(threw);
}

void test_zone_loops_and_external() {
    autopath::ZoneStore zones(std::vector<std::string>{"cluster.local"});
    add_standard_records(zones);

    const auto loop = zones.lookup("loop-a.ns.svc.cluster.local", TypeA);
    CHECK(loop.loop);
    CHECK(loop.rcode == Rcode::ServFail);

    autopath::ZoneStore external(std::vector<std::string>{"cluster.local"});
    external.add_record(Record::cname("ext.ns.svc.cluster.local", "outside.example"));
    const auto chain = external.lookup("ext.ns.svc.cluster.local", TypeA);
    CHECK(chain.rcode == Rcode::NoError);
    CHECK(chain.external_target.has_value());
    CHECK(*chain.external_target == "outside.example");
    CHECK(chain.answers.size() == 1);
    CHECK(chain.answers[0].type == TypeCNAME);
}

// ---------------------------------------------------------------------------
// Engine behaviour

void test_engine_internal_direct() {
    autopath::SearchPathRegistry registry;
    registry.set("10.0.0.10", standard_config());
    autopath::ZoneStore zones(std::vector<std::string>{"cluster.local"});
    add_standard_records(zones);
    int upstream_calls = 0;
    auto upstream = [&](const std::string&, std::uint16_t, std::uint16_t) {
        ++upstream_calls;
        return autopath::UpstreamAnswer{};
    };
    autopath::AutopathEngine engine(registry, zones, upstream);

    const auto packet = dns::encode_query(0x1234, "WEB.NS.SVC.CLUSTER.LOCAL", TypeA,
                                          dns::ClassIN, dns::FlagRD);
    const auto result = engine.handle(packet, "10.0.0.10");
    CHECK(result.responded());
    CHECK(!result.synthesized_cname);
    CHECK(result.rcode == Rcode::NoError);
    CHECK(upstream_calls == 0);

    dns::ParsedMessage message;
    if (!GET_RESPONSE(result, message)) {
        return;
    }
    CHECK(message.header.id == 0x1234);
    CHECK((message.header.flags & dns::FlagQR) != 0);
    CHECK((message.header.flags & dns::FlagAA) != 0);
    CHECK((message.header.flags & dns::FlagRD) != 0);
    CHECK(message.questions.size() == 1);
    CHECK(message.questions[0].name == "WEB.NS.SVC.CLUSTER.LOCAL");
    CHECK(message.answers.size() == 1);
    CHECK(message.answers[0].type == TypeA);
    CHECK(ipv4_text(message.answers[0]) == "10.0.0.1");
}

void test_engine_first_suffix_fallthrough() {
    autopath::SearchPathRegistry registry;
    registry.set("10.0.0.10", standard_config());
    autopath::ZoneStore zones(std::vector<std::string>{"cluster.local"});
    add_standard_records(zones);
    int upstream_calls = 0;
    auto upstream = [&](const std::string&, std::uint16_t, std::uint16_t) {
        ++upstream_calls;
        return autopath::UpstreamAnswer{};
    };
    autopath::AutopathEngine engine(registry, zones, upstream);

    const auto packet = dns::encode_query(1, "later.ns.svc.cluster.local", TypeA);
    const auto result = engine.handle(packet, "10.0.0.10");
    CHECK(result.responded());
    CHECK(result.synthesized_cname);
    CHECK(result.rcode == Rcode::NoError);
    CHECK(result.resolved_name == "later.svc.cluster.local");
    CHECK(result.candidates_tried == 2);
    CHECK(upstream_calls == 0);

    dns::ParsedMessage message;
    if (!GET_RESPONSE(result, message)) {
        return;
    }
    CHECK(message.answers.size() == 2);
    const Record* link = cname_link(message.answers, "later.ns.svc.cluster.local");
    CHECK(link != nullptr);
    if (link != nullptr) {
        CHECK(link->target == "later.svc.cluster.local");
    }
    const Record* address = first_of_type(message.answers, TypeA);
    CHECK(address != nullptr);
    if (address != nullptr) {
        CHECK(ipv4_text(*address) == "10.0.0.4");
        CHECK(address->name == "later.svc.cluster.local");
    }
}

void test_engine_external_root_and_equivalence() {
    autopath::SearchPathRegistry registry;
    registry.set("10.0.0.10", standard_config());
    autopath::ZoneStore zones(std::vector<std::string>{"cluster.local"});
    add_standard_records(zones);
    int upstream_calls = 0;
    auto upstream = [&](const std::string& name, std::uint16_t type,
                        std::uint16_t) -> autopath::UpstreamAnswer {
        ++upstream_calls;
        if (name == "api.example.com" && type == TypeA) {
            return {Rcode::NoError, {Record::a(name, "203.0.113.7")}};
        }
        return {Rcode::NxDomain, {}};
    };
    autopath::AutopathEngine engine(registry, zones, upstream);

    const auto packet =
        dns::encode_query(0x4242, "api.example.com.ns.svc.cluster.local", TypeA);
    const auto result = engine.handle(packet, "10.0.0.10");
    CHECK(result.responded());
    CHECK(result.synthesized_cname);
    CHECK(result.rcode == Rcode::NoError);
    CHECK(result.resolved_name == "api.example.com");
    CHECK(result.backend_queries == 4);
    CHECK(result.candidates_tried == 4);
    CHECK(upstream_calls == 1);

    dns::ParsedMessage message;
    if (!GET_RESPONSE(result, message)) {
        return;
    }
    CHECK(message.header.id == 0x4242);
    CHECK((message.header.flags & dns::FlagAA) == 0);
    CHECK(message.questions[0].name == "api.example.com.ns.svc.cluster.local");
    CHECK(message.answers.size() == 2);
    const Record* link = cname_link(message.answers,
                                   "api.example.com.ns.svc.cluster.local");
    CHECK(link != nullptr);
    if (link != nullptr) {
        CHECK(link->target == "api.example.com");
    }
    const Record* address = first_of_type(message.answers, TypeA);
    CHECK(address != nullptr);
    if (address != nullptr) {
        CHECK(ipv4_text(*address) == "203.0.113.7");
    }

    // The hop-by-hop client would issue four exchanges; autopath handles the
    // same base in one exchange and the terminal RRset is identical.
    const HopResult reference =
        hop_by_hop(zones, upstream, "api.example.com", TypeA, standard_config());
    CHECK(reference.queries == 4);
    CHECK(reference.rcode == Rcode::NoError);
    const Record* terminal = first_of_type(reference.answers, TypeA);
    CHECK(terminal != nullptr);
    if (terminal != nullptr) {
        CHECK(ipv4_text(*terminal) == "203.0.113.7");
    }
}

void test_engine_bare_short_name() {
    autopath::SearchPathRegistry registry;
    registry.set("10.0.0.10", standard_config());
    autopath::ZoneStore zones(std::vector<std::string>{"cluster.local"});
    add_standard_records(zones);
    int upstream_calls = 0;
    auto upstream = [&](const std::string&, std::uint16_t, std::uint16_t) {
        ++upstream_calls;
        return autopath::UpstreamAnswer{};
    };
    autopath::AutopathEngine engine(registry, zones, upstream);

    const auto packet = dns::encode_query(9, "web", TypeA);
    const auto result = engine.handle(packet, "10.0.0.10");
    CHECK(result.responded());
    CHECK(result.synthesized_cname);
    CHECK(result.rcode == Rcode::NoError);
    CHECK(result.resolved_name == "web.ns.svc.cluster.local");
    CHECK(result.candidates_tried == 1);

    dns::ParsedMessage message;
    if (!GET_RESPONSE(result, message)) {
        return;
    }
    CHECK(message.questions[0].name == "web");
    CHECK(message.answers.size() == 2);
    const Record* link = cname_link(message.answers, "web");
    CHECK(link != nullptr);
    if (link != nullptr) {
        CHECK(link->target == "web.ns.svc.cluster.local");
    }

    const HopResult reference =
        hop_by_hop(zones, upstream, "web", TypeA, standard_config());
    CHECK(reference.queries == 1);
    CHECK(reference.rcode == Rcode::NoError);
}

void test_engine_bare_external_tries_search_then_root() {
    autopath::SearchPathRegistry registry;
    registry.set("10.0.0.10", standard_config());
    autopath::ZoneStore zones(std::vector<std::string>{"cluster.local"});
    add_standard_records(zones);
    int upstream_calls = 0;
    auto upstream = [&](const std::string& name, std::uint16_t type,
                        std::uint16_t) -> autopath::UpstreamAnswer {
        ++upstream_calls;
        if (name == "api.example.com" && type == TypeA) {
            return {Rcode::NoError, {Record::a(name, "203.0.113.8")}};
        }
        return {Rcode::NxDomain, {}};
    };
    autopath::AutopathEngine engine(registry, zones, upstream);

    const auto packet = dns::encode_query(10, "api.example.com", TypeA);
    const auto result = engine.handle(packet, "10.0.0.10");
    CHECK(result.responded());
    CHECK(!result.synthesized_cname);
    CHECK(result.rcode == Rcode::NoError);
    CHECK(result.backend_queries == 4);
    CHECK(upstream_calls == 1);

    dns::ParsedMessage message;
    if (!GET_RESPONSE(result, message)) {
        return;
    }
    CHECK(message.questions[0].name == "api.example.com");
    CHECK(message.answers.size() == 1);
    CHECK(message.answers[0].type == TypeA);
    CHECK(ipv4_text(message.answers[0]) == "203.0.113.8");
}

void test_engine_all_missing_nxdomain() {
    autopath::SearchPathRegistry registry;
    registry.set("10.0.0.10", standard_config());
    autopath::ZoneStore zones(std::vector<std::string>{"cluster.local"});
    add_standard_records(zones);
    int upstream_calls = 0;
    auto upstream = [&](const std::string&, std::uint16_t, std::uint16_t) {
        ++upstream_calls;
        return autopath::UpstreamAnswer{};
    };
    autopath::AutopathEngine engine(registry, zones, upstream);

    const auto packet =
        dns::encode_query(11, "missing.example.com.ns.svc.cluster.local", TypeA);
    const auto result = engine.handle(packet, "10.0.0.10");
    CHECK(result.responded());
    CHECK(!result.synthesized_cname);
    CHECK(result.rcode == Rcode::NxDomain);
    CHECK(result.backend_queries == 4);
    CHECK(upstream_calls == 1);

    dns::ParsedMessage message;
    if (!GET_RESPONSE(result, message)) {
        return;
    }
    CHECK(message.questions[0].name == "missing.example.com.ns.svc.cluster.local");
    CHECK(message.answers.empty());
    CHECK((message.header.flags & dns::FlagRcodeMask) ==
          static_cast<std::uint16_t>(Rcode::NxDomain));
}

void test_engine_ndots_order() {
    autopath::SearchPathRegistry registry;
    registry.set("10.0.0.10", standard_config(2));
    autopath::ZoneStore zones(std::vector<std::string>{"cluster.local"});
    zones.add_record(Record::a("a.b.example.ns.svc.cluster.local", "10.0.0.9"));
    int upstream_calls = 0;
    bool root_resolved = false;
    auto upstream = [&](const std::string& name, std::uint16_t type,
                        std::uint16_t) -> autopath::UpstreamAnswer {
        ++upstream_calls;
        if (name == "a.b.example" && type == TypeA) {
            root_resolved = true;
            return {Rcode::NoError, {Record::a(name, "203.0.113.9")}};
        }
        return {Rcode::NxDomain, {}};
    };
    autopath::AutopathEngine engine(registry, zones, upstream);

    // With ndots=2, base has two dots and is tried first.
    const auto direct_packet = dns::encode_query(12, "a.b.example", TypeA);
    const auto direct = engine.handle(direct_packet, "10.0.0.10");
    CHECK(direct.responded());
    CHECK(!direct.synthesized_cname);
    CHECK(direct.rcode == Rcode::NoError);
    CHECK(root_resolved);
    CHECK(direct.backend_queries == 1);

    // With ndots=5 the search suffixes come first; the first internal hit is
    // returned through a CNAME.
    autopath::SearchPathRegistry registry5;
    registry5.set("10.0.0.10", standard_config(5));
    autopath::AutopathEngine engine5(registry5, zones, upstream);
    const auto search_packet = dns::encode_query(13, "a.b.example", TypeA);
    const auto search = engine5.handle(search_packet, "10.0.0.10");
    CHECK(search.responded());
    CHECK(search.synthesized_cname);
    CHECK(search.resolved_name == "a.b.example.ns.svc.cluster.local");
}

void test_engine_unmapped_source() {
    autopath::SearchPathRegistry registry;
    autopath::ZoneStore zones(std::vector<std::string>{"cluster.local"});
    add_standard_records(zones);
    int upstream_calls = 0;
    auto upstream = [&](const std::string& name, std::uint16_t type,
                        std::uint16_t) -> autopath::UpstreamAnswer {
        ++upstream_calls;
        if (name == "api.example.com" && type == TypeA) {
            return {Rcode::NoError, {Record::a(name, "203.0.113.10")}};
        }
        return {Rcode::NxDomain, {}};
    };
    autopath::AutopathEngine engine(registry, zones, upstream);

    const auto internal_packet =
        dns::encode_query(14, "web.ns.svc.cluster.local", TypeA);
    const auto internal = engine.handle(internal_packet, "10.0.0.99");
    CHECK(internal.responded());
    CHECK(internal.rcode == Rcode::NoError);
    CHECK(!internal.autopath_applied);

    const auto external_packet = dns::encode_query(15, "api.example.com", TypeA);
    const auto external = engine.handle(external_packet, "10.0.0.99");
    CHECK(external.responded());
    CHECK(external.rcode == Rcode::NoError);
    CHECK(!external.autopath_applied);
    CHECK(upstream_calls == 1);
}

void test_engine_case_insensitive() {
    autopath::SearchPathRegistry registry;
    autopath::SearchConfig config;
    config.search_domains = {"NS.SVC.CLUSTER.LOCAL.", "SVC.CLUSTER.LOCAL.",
                             "CLUSTER.LOCAL.", "."};
    config.ndots = 5;
    registry.set("10.0.0.10", config);
    autopath::ZoneStore zones(std::vector<std::string>{"cluster.local"});
    add_standard_records(zones);
    int upstream_calls = 0;
    auto upstream = [&](const std::string& name, std::uint16_t type,
                        std::uint16_t) -> autopath::UpstreamAnswer {
        ++upstream_calls;
        if (name == "api.example.com" && type == TypeA) {
            return {Rcode::NoError, {Record::a(name, "203.0.113.11")}};
        }
        return {Rcode::NxDomain, {}};
    };
    autopath::AutopathEngine engine(registry, zones, upstream);

    const auto packet =
        dns::encode_query(16, "API.EXAMPLE.COM.NS.SVC.CLUSTER.LOCAL", TypeA);
    const auto result = engine.handle(packet, "10.0.0.10");
    CHECK(result.responded());
    CHECK(result.synthesized_cname);
    CHECK(result.resolved_name == "api.example.com");

    dns::ParsedMessage message;
    if (!GET_RESPONSE(result, message)) {
        return;
    }
    CHECK(message.questions[0].name == "API.EXAMPLE.COM.NS.SVC.CLUSTER.LOCAL");
    CHECK(message.questions[0].canonical ==
          "api.example.com.ns.svc.cluster.local");
    const Record* link =
        cname_link(message.answers, "API.EXAMPLE.COM.NS.SVC.CLUSTER.LOCAL");
    CHECK(link != nullptr);
    if (link != nullptr) {
        CHECK(link->target == "api.example.com");
    }
}

void test_engine_wildcard_candidate() {
    autopath::SearchPathRegistry registry;
    registry.set("10.0.0.10", standard_config());
    autopath::ZoneStore zones(std::vector<std::string>{"cluster.local"});
    zones.add_record(Record::a("*.ns.svc.cluster.local", "10.9.9.9"));
    int upstream_calls = 0;
    auto upstream = [&](const std::string&, std::uint16_t, std::uint16_t) {
        ++upstream_calls;
        return autopath::UpstreamAnswer{};
    };
    autopath::AutopathEngine engine(registry, zones, upstream);

    const auto direct_packet =
        dns::encode_query(17, "wildcard.ns.svc.cluster.local", TypeA);
    const auto direct = engine.handle(direct_packet, "10.0.0.10");
    CHECK(direct.responded());
    CHECK(!direct.synthesized_cname);
    CHECK(direct.rcode == Rcode::NoError);

    dns::ParsedMessage direct_message;
    if (!GET_RESPONSE(direct, direct_message)) {
        return;
    }
    CHECK(direct_message.answers.size() == 1);
    CHECK(direct_message.answers[0].name == "wildcard.ns.svc.cluster.local");
    CHECK(ipv4_text(direct_message.answers[0]) == "10.9.9.9");

    const auto bare_packet = dns::encode_query(18, "wildcard", TypeA);
    const auto bare = engine.handle(bare_packet, "10.0.0.10");
    CHECK(bare.responded());
    CHECK(bare.synthesized_cname);
    CHECK(bare.resolved_name == "wildcard.ns.svc.cluster.local");
    dns::ParsedMessage bare_message;
    if (GET_RESPONSE(bare, bare_message)) {
        const Record* address = first_of_type(bare_message.answers, TypeA);
        CHECK(address != nullptr);
        if (address != nullptr) {
            CHECK(ipv4_text(*address) == "10.9.9.9");
        }
    }
}

void test_engine_aaaa_and_srv() {
    autopath::SearchPathRegistry registry;
    registry.set("10.0.0.10", standard_config());
    autopath::ZoneStore zones(std::vector<std::string>{"cluster.local"});
    add_standard_records(zones);
    auto upstream = [](const std::string&, std::uint16_t, std::uint16_t) {
        return autopath::UpstreamAnswer{};
    };
    autopath::AutopathEngine engine(registry, zones, upstream);

    const auto aaaa_packet = dns::encode_query(19, "v6.ns.svc.cluster.local", TypeAAAA);
    const auto aaaa = engine.handle(aaaa_packet, "10.0.0.10");
    CHECK(aaaa.responded());
    CHECK(aaaa.rcode == Rcode::NoError);
    dns::ParsedMessage aaaa_message;
    if (GET_RESPONSE(aaaa, aaaa_message)) {
        const Record* record = first_of_type(aaaa_message.answers, TypeAAAA);
        CHECK(record != nullptr);
        const auto expected = autopath::IpAddress::parse("2001:db8::1");
        CHECK(expected.has_value());
        if (record != nullptr && expected) {
            CHECK(record->ipv6 == expected->bytes);
        }
    }

    const auto srv_packet =
        dns::encode_query(20, "_http._tcp.ns.svc.cluster.local", TypeSRV);
    const auto srv = engine.handle(srv_packet, "10.0.0.10");
    CHECK(srv.responded());
    CHECK(srv.rcode == Rcode::NoError);
    dns::ParsedMessage srv_message;
    if (GET_RESPONSE(srv, srv_message)) {
        const Record* record = first_of_type(srv_message.answers, TypeSRV);
        CHECK(record != nullptr);
        if (record != nullptr) {
            CHECK(record->srv_data.priority == 1);
            CHECK(record->srv_data.weight == 2);
            CHECK(record->srv_data.port == 8080);
            CHECK(record->srv_data.target == "web.ns.svc.cluster.local");
        }
    }

    const auto aaaa_bare_packet = dns::encode_query(27, "v6svc", TypeAAAA);
    const auto aaaa_bare = engine.handle(aaaa_bare_packet, "10.0.0.10");
    CHECK(aaaa_bare.responded());
    CHECK(aaaa_bare.synthesized_cname);
    CHECK(aaaa_bare.resolved_name == "v6svc.svc.cluster.local");
    dns::ParsedMessage aaaa_bare_message;
    if (GET_RESPONSE(aaaa_bare, aaaa_bare_message)) {
        const Record* record = first_of_type(aaaa_bare_message.answers, TypeAAAA);
        CHECK(record != nullptr);
        const auto expected = autopath::IpAddress::parse("2001:db8::9");
        if (record != nullptr && expected) {
            CHECK(record->ipv6 == expected->bytes);
        }
    }

    const auto srv_bare_packet = dns::encode_query(28, "_http._tcp", TypeSRV);
    const auto srv_bare = engine.handle(srv_bare_packet, "10.0.0.10");
    CHECK(srv_bare.responded());
    CHECK(srv_bare.synthesized_cname);
    CHECK(srv_bare.resolved_name == "_http._tcp.ns.svc.cluster.local");
    dns::ParsedMessage srv_bare_message;
    if (GET_RESPONSE(srv_bare, srv_bare_message)) {
        const Record* record = first_of_type(srv_bare_message.answers, TypeSRV);
        CHECK(record != nullptr);
        if (record != nullptr) {
            CHECK(record->srv_data.port == 8080);
        }
    }
}

void test_engine_cname_loops() {
    autopath::SearchPathRegistry registry;
    registry.set("10.0.0.10", standard_config());
    autopath::ZoneStore zones(std::vector<std::string>{"cluster.local"});
    add_standard_records(zones);
    int upstream_calls = 0;
    auto upstream = [&](const std::string& name, std::uint16_t,
                        std::uint16_t) -> autopath::UpstreamAnswer {
        ++upstream_calls;
        if (name == "loopy.example") {
            return {Rcode::NoError,
                    {Record::cname("loopy.example", "other.example"),
                     Record::cname("other.example", "loopy.example")}};
        }
        return {Rcode::NxDomain, {}};
    };
    autopath::AutopathEngine engine(registry, zones, upstream);

    const auto zone_loop =
        dns::encode_query(22, "loop-a.ns.svc.cluster.local", TypeA);
    const auto zone_result = engine.handle(zone_loop, "10.0.0.10");
    CHECK(zone_result.responded());
    CHECK(zone_result.rcode == Rcode::ServFail);
    CHECK(!zone_result.synthesized_cname);

    const auto upstream_loop = dns::encode_query(23, "loopy.example", TypeA);
    const auto upstream_result = engine.handle(upstream_loop, "10.0.0.10");
    CHECK(upstream_result.responded());
    CHECK(upstream_result.rcode == Rcode::ServFail);
    CHECK(upstream_calls == 1);
}

void test_engine_flags() {
    autopath::SearchPathRegistry registry;
    registry.set("10.0.0.10", standard_config());
    autopath::ZoneStore zones(std::vector<std::string>{"cluster.local"});
    add_standard_records(zones);
    auto upstream = [](const std::string&, std::uint16_t, std::uint16_t) {
        return autopath::UpstreamAnswer{};
    };
    autopath::AutopathEngine engine(registry, zones, upstream);

    const auto packet = dns::encode_query(0xabcd, "web.ns.svc.cluster.local", TypeA,
                                          dns::ClassIN, dns::FlagRD | dns::FlagCD);
    const auto result = engine.handle(packet, "10.0.0.10");
    CHECK(result.responded());
    dns::ParsedMessage message;
    if (!GET_RESPONSE(result, message)) {
        return;
    }
    CHECK(message.header.id == 0xabcd);
    CHECK((message.header.flags & dns::FlagQR) != 0);
    CHECK((message.header.flags & dns::FlagAA) != 0);
    CHECK((message.header.flags & dns::FlagRD) != 0);
    CHECK((message.header.flags & dns::FlagCD) != 0);
    CHECK((message.header.flags & dns::FlagRA) != 0);
}

void test_engine_malformed_interception() {
    autopath::SearchPathRegistry registry;
    registry.set("10.0.0.10", standard_config());
    autopath::ZoneStore zones(std::vector<std::string>{"cluster.local"});
    add_standard_records(zones);
    int upstream_calls = 0;
    auto upstream = [&](const std::string&, std::uint16_t, std::uint16_t) {
        ++upstream_calls;
        return autopath::UpstreamAnswer{};
    };
    autopath::AutopathEngine engine(registry, zones, upstream);

    std::vector<std::vector<std::uint8_t>> packets;
    packets.push_back(std::vector<std::uint8_t>(5, 0));

    std::vector<std::uint8_t> qr = dns::encode_query(1, "a.example", TypeA);
    qr[2] = 0x80;
    packets.push_back(qr);

    packets.push_back(header_only(1, dns::FlagRD, 0, 0, 0, 0));
    packets.push_back(raw_query_name(long_name(254), 1, dns::FlagRD));
    packets.push_back(raw_query_name(std::string(64, 'a'), 1, dns::FlagRD));

    std::vector<std::uint8_t> self_pointer = header_only(1, dns::FlagRD, 1, 0, 0, 0);
    self_pointer.push_back(0xc0);
    self_pointer.push_back(0x0c);
    self_pointer.push_back(0);
    self_pointer.push_back(1);
    self_pointer.push_back(0);
    self_pointer.push_back(1);
    packets.push_back(self_pointer);

    std::vector<std::uint8_t> reserved = header_only(1, dns::FlagRD, 1, 0, 0, 0);
    reserved.push_back(0x80);
    reserved.push_back(0);
    reserved.push_back(1);
    reserved.push_back(0);
    reserved.push_back(1);
    packets.push_back(reserved);

    std::vector<std::uint8_t> trailing = dns::encode_query(1, "a.example", TypeA);
    trailing.push_back(0xff);
    packets.push_back(trailing);

    std::vector<std::uint8_t> opcode = dns::encode_query(1, "a.example", TypeA);
    opcode[2] = 0x08;
    packets.push_back(opcode);

    for (const auto& packet : packets) {
        const auto result = engine.handle(packet, "10.0.0.10");
        CHECK(result.status == autopath::HandleStatus::Malformed);
        CHECK(result.dropped);
        CHECK(result.response.empty());
    }
    CHECK(upstream_calls == 0);
}

void test_engine_cname_external_chain() {
    autopath::SearchPathRegistry registry;
    registry.set("10.0.0.10", standard_config());
    autopath::ZoneStore zones(std::vector<std::string>{"cluster.local"});
    zones.add_record(Record::cname("ext.ns.svc.cluster.local", "outside.example"));
    int upstream_calls = 0;
    auto upstream = [&](const std::string& name, std::uint16_t type,
                        std::uint16_t) -> autopath::UpstreamAnswer {
        ++upstream_calls;
        if (name == "outside.example" && type == TypeA) {
            return {Rcode::NoError, {Record::a(name, "198.51.100.1")}};
        }
        return {Rcode::NxDomain, {}};
    };
    autopath::AutopathEngine engine(registry, zones, upstream);

    const auto packet = dns::encode_query(24, "ext.ns.svc.cluster.local", TypeA);
    const auto result = engine.handle(packet, "10.0.0.10");
    CHECK(result.responded());
    CHECK(result.rcode == Rcode::NoError);
    CHECK(upstream_calls == 1);
    dns::ParsedMessage message;
    if (GET_RESPONSE(result, message)) {
        CHECK(message.answers.size() == 2);
        CHECK(message.answers[0].type == TypeCNAME);
        CHECK(message.answers[0].target == "outside.example");
        CHECK(message.answers[1].type == TypeA);
        CHECK((message.header.flags & dns::FlagAA) == 0);
    }
}

void test_engine_later_suffix_short_circuit() {
    autopath::SearchPathRegistry registry;
    registry.set("10.0.0.10", standard_config());
    autopath::ZoneStore zones(std::vector<std::string>{"cluster.local"});
    add_standard_records(zones);
    int upstream_calls = 0;
    auto upstream = [&](const std::string& name, std::uint16_t type,
                        std::uint16_t) -> autopath::UpstreamAnswer {
        ++upstream_calls;
        if (name == "api.example.com" && type == TypeA) {
            return {Rcode::NoError, {Record::a(name, "203.0.113.12")}};
        }
        return {Rcode::NxDomain, {}};
    };
    autopath::AutopathEngine engine(registry, zones, upstream);

    // The client has already reached the second search step; autopath must
    // finish the remaining steps (cluster.local and the root name).
    const auto packet =
        dns::encode_query(25, "api.example.com.svc.cluster.local", TypeA);
    const auto result = engine.handle(packet, "10.0.0.10");
    CHECK(result.responded());
    CHECK(result.synthesized_cname);
    CHECK(result.rcode == Rcode::NoError);
    CHECK(result.base_name == "api.example.com");
    CHECK(result.resolved_name == "api.example.com");
    CHECK(result.backend_queries == 3);
    CHECK(upstream_calls == 1);

    dns::ParsedMessage message;
    if (GET_RESPONSE(result, message)) {
        CHECK(message.questions[0].name == "api.example.com.svc.cluster.local");
        CHECK(message.answers.size() == 2);
        const Record* link =
            cname_link(message.answers, "api.example.com.svc.cluster.local");
        CHECK(link != nullptr);
        if (link != nullptr) {
            CHECK(link->target == "api.example.com");
        }
    }
}

void test_engine_upstream_cname_tail() {
    autopath::SearchPathRegistry registry;
    registry.set("10.0.0.10", standard_config());
    autopath::ZoneStore zones(std::vector<std::string>{"cluster.local"});
    zones.add_record(Record::cname("ext.ns.svc.cluster.local", "outside.example"));
    int upstream_calls = 0;
    auto upstream = [&](const std::string& name, std::uint16_t type,
                        std::uint16_t) -> autopath::UpstreamAnswer {
        ++upstream_calls;
        if (name == "outside.example" && type == TypeA) {
            return {Rcode::NoError,
                    {Record::cname("outside.example", "final.example")}};
        }
        if (name == "final.example" && type == TypeA) {
            return {Rcode::NoError, {Record::a("final.example", "198.51.100.2")}};
        }
        return {Rcode::NxDomain, {}};
    };
    autopath::AutopathEngine engine(registry, zones, upstream);

    const auto packet = dns::encode_query(26, "ext.ns.svc.cluster.local", TypeA);
    const auto result = engine.handle(packet, "10.0.0.10");
    CHECK(result.responded());
    CHECK(result.rcode == Rcode::NoError);
    CHECK(upstream_calls == 2);
    dns::ParsedMessage message;
    if (GET_RESPONSE(result, message)) {
        CHECK(message.answers.size() == 3);
        CHECK(message.answers[0].type == TypeCNAME);
        CHECK(message.answers[0].target == "outside.example");
        CHECK(message.answers[1].type == TypeCNAME);
        CHECK(message.answers[1].target == "final.example");
        CHECK(message.answers[2].type == TypeA);
        CHECK(ipv4_text(message.answers[2]) == "198.51.100.2");
    }
}

void test_engine_synthesized_loop_rejected() {
    autopath::SearchPathRegistry registry;
    autopath::SearchConfig config;
    config.search_domains = {"ns.svc.cluster.local", "external.test"};
    config.ndots = 5;
    registry.set("10.0.0.10", config);

    autopath::ZoneStore zones(std::vector<std::string>{"cluster.local"});
    int upstream_calls = 0;
    auto upstream = [&](const std::string& name, std::uint16_t type,
                        std::uint16_t) -> autopath::UpstreamAnswer {
        ++upstream_calls;
        if (name == "q.example.external.test" && type == TypeA) {
            // The candidate resolves, but its chain points back to the
            // original question name.  Synthesizing the autopath CNAME would
            // create Q -> candidate -> Q, so the engine must SERVFAIL.
            return {Rcode::NoError,
                    {Record::cname(name, "q.example.ns.svc.cluster.local"),
                     Record::a("q.example.ns.svc.cluster.local", "10.1.1.1")}};
        }
        return {Rcode::NxDomain, {}};
    };
    autopath::AutopathEngine engine(registry, zones, upstream);

    const auto packet =
        dns::encode_query(29, "q.example.ns.svc.cluster.local", TypeA);
    const auto result = engine.handle(packet, "10.0.0.10");
    CHECK(result.responded());
    CHECK(result.rcode == Rcode::ServFail);
    CHECK(!result.synthesized_cname);
    CHECK(upstream_calls == 1);
    dns::ParsedMessage message;
    if (GET_RESPONSE(result, message)) {
        CHECK(message.answers.empty());
        CHECK(message.questions[0].name == "q.example.ns.svc.cluster.local");
    }
}

// ---------------------------------------------------------------------------

struct TestCase {
    const char* name;
    void (*fn)();
};

} // namespace

int main() {
    const std::vector<TestCase> tests = {
        {"wire roundtrip", test_wire_roundtrip},
        {"wire response roundtrip", test_wire_response_roundtrip},
        {"wire compression pointer", test_wire_compression_pointer},
        {"wire length limits", test_wire_length_limits},
        {"wire malformed", test_wire_malformed},
        {"wire EDNS query", test_wire_edns_query},
        {"ip and registry", test_ip_and_registry},
        {"search candidate order", test_search_candidate_order},
        {"zone positive and nodata", test_zone_positive_and_nodata},
        {"zone cname and chain", test_zone_cname_and_chain},
        {"zone wildcards", test_zone_wildcards},
        {"zone loops and external", test_zone_loops_and_external},
        {"engine internal direct", test_engine_internal_direct},
        {"engine first suffix fallthrough", test_engine_first_suffix_fallthrough},
        {"engine external root and equivalence", test_engine_external_root_and_equivalence},
        {"engine bare short name", test_engine_bare_short_name},
        {"engine bare external search then root", test_engine_bare_external_tries_search_then_root},
        {"engine all missing", test_engine_all_missing_nxdomain},
        {"engine ndots order", test_engine_ndots_order},
        {"engine unmapped source", test_engine_unmapped_source},
        {"engine case insensitive", test_engine_case_insensitive},
        {"engine wildcard candidate", test_engine_wildcard_candidate},
        {"engine AAAA and SRV", test_engine_aaaa_and_srv},
        {"engine cname loops", test_engine_cname_loops},
        {"engine flags", test_engine_flags},
        {"engine malformed interception", test_engine_malformed_interception},
        {"engine cname external chain", test_engine_cname_external_chain},
        {"engine later suffix short circuit", test_engine_later_suffix_short_circuit},
        {"engine upstream cname tail", test_engine_upstream_cname_tail},
        {"engine synthesized loop rejected", test_engine_synthesized_loop_rejected},
    };

    for (const TestCase& test : tests) {
        const int before = failures;
        test.fn();
        if (failures == before) {
            std::cout << "ok   " << test.name << '\n';
        } else {
            std::cout << "FAIL " << test.name << " (" << (failures - before)
                      << " checks)\n";
        }
    }

    if (failures != 0) {
        std::cerr << failures << " check(s) failed\n";
        return EXIT_FAILURE;
    }
    std::cout << "all tests passed\n";
    return EXIT_SUCCESS;
}
