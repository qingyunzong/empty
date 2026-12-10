// SPDX-License-Identifier: MIT
// Correctness tests for the RFC 2516 PPPoE parser.

#include "pppoe/pppoe.hpp"

#include <cstdlib>
#include <cstdio>
#include <optional>
#include <string_view>
#include <vector>

#include "frame_builder.hpp"

using namespace pppoe;
using namespace pppoe_test;

namespace {

int g_checks = 0;

void check(bool condition, std::string_view label) {
    ++g_checks;
    if (!condition) {
        std::fprintf(stderr, "CHECK FAILED: %.*s\n",
                     static_cast<int>(label.size()), label.data());
        std::abort();
    }
}

void expect_status(const std::vector<uint8_t>& frame, Status expected,
                   ParsePolicy policy = {}, std::string_view label = {}) {
    ParseResult result = parse_pppoe(frame, policy);
    check(result.status == expected, label);
}

std::vector<uint8_t> discovery_frame(
    uint8_t code, uint16_t session_id, std::vector<TagSpec> tags,
    std::optional<uint16_t> force_len = std::nullopt) {
    PppoeFrameBuilder builder;
    builder.set_code(code).set_session_id(session_id).tags(std::move(tags));
    if (force_len) builder.force_length(*force_len);
    return builder.build();
}

const std::vector<TagSpec> kValidTags{
    TagSpec::service_name({}),
    TagSpec::host_uniq({0xDE, 0xAD, 0xBE, 0xEF}),
    TagSpec::ac_cookie({0x10, 0x20, 0x30, 0x40}),
    TagSpec::eol(),
};

void test_header_validation() {
    expect_status({}, Status::TruncatedHeader, {}, "empty frame");
    expect_status({0x11}, Status::TruncatedHeader, {}, "one byte");

    std::vector<uint8_t> five(5, 0x11);
    expect_status(five, Status::TruncatedHeader, {}, "five bytes");

    auto bad_ver = discovery_frame(0x09, 0, kValidTags);
    bad_ver[0] = 0x21;  // VER != 1
    expect_status(bad_ver, Status::BadVersionType, {}, "bad version");

    auto bad_type = discovery_frame(0x09, 0, kValidTags);
    bad_type[0] = 0x12;  // TYPE != 1
    expect_status(bad_type, Status::BadVersionType, {}, "bad type");

    auto unknown_code = discovery_frame(0x09, 0, kValidTags);
    unknown_code[1] = 0x01;
    expect_status(unknown_code, Status::UnknownCode, {}, "unknown code");
}

void test_session_id_constraints() {
    expect_status(discovery_frame(0x09, 0x1234, kValidTags),
                  Status::DiscoverySessionIdMustBeZero, {}, "PADI sid!=0");
    expect_status(discovery_frame(0x07, 1, kValidTags),
                  Status::DiscoverySessionIdMustBeZero, {}, "PADO sid!=0");
    expect_status(discovery_frame(0x19, 1, kValidTags),
                  Status::DiscoverySessionIdMustBeZero, {}, "PADR sid!=0");

    expect_status(discovery_frame(0x65, 0, kValidTags),
                  Status::SessionIdMustBeNonZero, {}, "PADS sid==0");
    expect_status(discovery_frame(0xA7, 0, kValidTags),
                  Status::SessionIdMustBeNonZero, {}, "PADT sid==0");

    PppoeFrameBuilder session;
    session.set_code(0x00).set_session_id(0)
        .raw_payload({0xFF, 0x03, 0x00, 0x21});
    expect_status(session.build(), Status::SessionIdMustBeNonZero,
                  {}, "session sid==0");
}

void test_length_closure() {
    expect_status(discovery_frame(0x09, 0, kValidTags, 0xFFFF),
                  Status::LengthExceedsBuffer, {}, "length over buffer");

    auto full = discovery_frame(0x09, 0, kValidTags);
    const uint16_t real_length = static_cast<uint16_t>(full.size() - 6);
    expect_status(discovery_frame(0x09, 0, kValidTags,
                                  static_cast<uint16_t>(real_length - 3)),
                  Status::TagChainNotClosed, {}, "length cuts a tag");

    // Cutting mid value triggers the value-truncation guard instead.
    expect_status(discovery_frame(0x09, 0, kValidTags,
                                  static_cast<uint16_t>(real_length - 6)),
                  Status::TagValueTruncated, {}, "length cuts a value");

    PppoeFrameBuilder padded;
    padded.set_code(0x09).tags(kValidTags).pad(8);
    expect_status(padded.build(), Status::Ok, ParsePolicy::rfc_default(),
                  "padding accepted by default");
    expect_status(padded.build(), Status::LengthNotExact,
                  ParsePolicy::strict(), "padding rejected when strict");

    PppoeFrameBuilder evil;
    std::vector<uint8_t> bad;
    put_be16(bad, 0x0103);              // Host-Uniq
    put_be16(bad, 0x0100);              // claims 256 bytes
    bad.insert(bad.end(), {1, 2, 3});  // only 3 present
    evil.set_code(0x09).raw_payload(std::move(bad));
    expect_status(evil.build(), Status::TagValueTruncated, {},
                  "tag value overrun");

    PppoeFrameBuilder short_tag;
    short_tag.set_code(0x09).raw_payload({0x01, 0x01});
    expect_status(short_tag.build(), Status::TagChainNotClosed, {},
                  "dangling tag header");

    std::vector<TagSpec> no_eol{
        TagSpec::service_name({}), TagSpec::host_uniq({0xAA})};
    expect_status(discovery_frame(0x09, 0, no_eol),
                  Status::TagChainNotClosed, {}, "missing EOL");

    std::vector<TagSpec> bad_eol{TagSpec{0x0000, {0x01}}};
    expect_status(discovery_frame(0x09, 0, bad_eol),
                  Status::EndOfListNotNull, {}, "nonzero EOL length");

    std::vector<TagSpec> trailing{TagSpec::eol(),
                                  TagSpec::host_uniq({1})};
    expect_status(discovery_frame(0x09, 0, trailing),
                  Status::TagChainNotClosed, {}, "trailing after EOL");
    expect_status(discovery_frame(0x09, 0, trailing), Status::Ok,
                  ParsePolicy::permissive(), "trailing EOL permissive");
}

void test_host_uniq_and_cookie_limits() {
    std::vector<uint8_t> big(257, 0x7F);
    std::vector<TagSpec> over_hu{TagSpec::host_uniq(big), TagSpec::eol()};
    expect_status(discovery_frame(0x09, 0, over_hu),
                  Status::HostUniqTooLong, {}, "host-uniq over cap");

    std::vector<uint8_t> at_limit(256, 0x7F);
    std::vector<TagSpec> at_cap{TagSpec::host_uniq(at_limit),
                                TagSpec::eol()};
    expect_status(discovery_frame(0x09, 0, at_cap), Status::Ok,
                  ParsePolicy::rfc_default(), "host-uniq at cap ok");

    std::vector<TagSpec> empty_cookie{TagSpec::ac_cookie({}),
                                      TagSpec::eol()};
    expect_status(discovery_frame(0x07, 0, empty_cookie),
                  Status::AcCookieTooShort, {}, "empty cookie rejected");

    std::vector<uint8_t> cookie(257, 0x55);
    std::vector<TagSpec> over_cookie{TagSpec::ac_cookie(cookie),
                                     TagSpec::eol()};
    expect_status(discovery_frame(0x07, 0, over_cookie),
                  Status::AcCookieTooLong, {}, "cookie over cap");

    std::vector<TagSpec> dup_hu{TagSpec::host_uniq({1}),
                                TagSpec::host_uniq({2}), TagSpec::eol()};
    expect_status(discovery_frame(0x09, 0, dup_hu),
                  Status::DuplicateHostUniq, {}, "duplicate host-uniq");

    std::vector<TagSpec> dup_cookie{TagSpec::ac_cookie({1}),
                                    TagSpec::ac_cookie({2}),
                                    TagSpec::eol()};
    expect_status(discovery_frame(0x07, 0, dup_cookie),
                  Status::DuplicateAcCookie, {}, "duplicate cookie");
}

void test_valid_frames_and_views() {
    // Empty discovery payload: no tag chain is possible, so it must fail
    // closed rather than read uninitialized memory.
    PppoeFrameBuilder empty_disc;
    empty_disc.set_code(0x09).raw_payload({});
    expect_status(empty_disc.build(), Status::TagChainNotClosed,
                  {}, "empty discovery payload rejected");

    // Zero-length session payload is legal (no tags at session stage).
    PppoeFrameBuilder empty_session;
    empty_session.set_code(0x00).set_session_id(0x0001).raw_payload({});
    ParseResult empty = parse_pppoe(empty_session.build());
    check(empty.ok() && empty.packet.session_data.empty(),
          "empty session payload accepted");

    auto frame = discovery_frame(0x09, 0, kValidTags);
    ParseResult result = parse_pppoe(frame);
    check(result.ok(), "valid PADI parses");
    const auto& p = result.packet;
    check(p.code == Code::Padi, "PADI code");
    check(p.session_id == 0, "PADI sid");
    check(p.ethertype == EtherType::PppoeDiscovery, "discovery ethertype");
    check(p.payload_length == frame.size() - 6, "payload length");
    check(p.tag_count == 3, "non-EOL tag count");
    check(p.has_host_uniq() && p.host_uniq.size() == 4, "host-uniq view");
    check(p.host_uniq[0] == 0xDE && p.host_uniq[3] == 0xEF,
          "host-uniq content");
    check(p.has_ac_cookie() && p.ac_cookie.size() == 4, "cookie view");
    check(p.host_uniq.data() >= frame.data() &&
              p.host_uniq.data() + p.host_uniq.size() <=
                  frame.data() + frame.size(),
          "host-uniq view in bounds");

    std::vector<TagSpec> pads_tags{TagSpec{0x0201, {0x02, 0x03}},
                                   TagSpec::eol()};
    auto pads = discovery_frame(0x65, 0x4242, pads_tags);
    ParseResult pads_result = parse_pppoe(pads);
    check(pads_result.ok(), "valid PADS parses");
    check(pads_result.packet.session_id == 0x4242, "PADS sid preserved");

    PppoeFrameBuilder session;
    session.set_code(0x00).set_session_id(0x0100)
        .raw_payload({0xC0, 0x21, 0x01, 0x01, 0x00});
    auto session_frame = session.build();
    ParseResult s = parse_pppoe(session_frame);
    check(s.ok(), "session frame parses");
    check(s.packet.session_data.size() == 5, "session data view");
    check(s.packet.session_data[2] == 0x01, "session data content");
    check(s.packet.ethertype == EtherType::PppoeSession,
          "session ethertype");
}

void test_ethernet_framing() {
    auto padi = discovery_frame(0x09, 0, kValidTags);

    auto untagged = wrap_ethernet(padi, 0x8863);
    EthernetParseOptions opts;
    check(parse_ethernet(untagged, opts).ok(), "untagged ethernet");

    auto tagged = wrap_ethernet(padi, 0x8863, {0x8100});
    check(!parse_ethernet(tagged, opts).ok(),
          "vlan rejected when untagged-only");
    opts.vlan_mode = VlanMode::SingleTag;
    check(parse_ethernet(tagged, opts).ok(), "single vlan accepted");

    auto qinq = wrap_ethernet(padi, 0x8863, {0x88A8, 0x8100});
    check(!parse_ethernet(qinq, opts).ok(), "qinq rejected in single mode");
    opts.vlan_mode = VlanMode::QinQ;
    check(parse_ethernet(qinq, opts).ok(), "qinq accepted");

    auto triple =
        wrap_ethernet(padi, 0x8863, {0x88A8, 0x8100, 0x8100});
    check(parse_ethernet(triple, opts).status ==
              Status::VlanLimitExceeded,
          "triple tag rejected");

    auto wrong_ethertype = wrap_ethernet(padi, 0x0800);
    check(parse_ethernet(wrong_ethertype, opts).status ==
              Status::UnknownEtherType,
          "IPv4 ethertype rejected");

    auto session = PppoeFrameBuilder()
                       .set_code(0x00).set_session_id(0x0100)
                       .raw_payload({0xFF, 0x03})
                       .build();
    auto mismatched = wrap_ethernet(session, 0x8863);
    check(parse_ethernet(mismatched, opts).status == Status::StageMismatch,
          "stage mismatch detected");

    std::vector<uint8_t> short_frame(13, 0);
    check(parse_ethernet(short_frame, opts).status ==
              Status::TruncatedEthernetHeader,
          "short ethernet rejected");
}

// Every prefix length must either parse (full frame) or yield a defined
// error; under ASan/UBSan this proves no malformed length escapes bounds.
void test_all_prefixes() {
    auto frame = discovery_frame(0x09, 0, kValidTags);
    for (std::size_t len = 0; len <= frame.size(); ++len) {
        ParseResult result = parse_pppoe(std::span(frame.data(), len));
        if (len == frame.size()) {
            check(result.ok(), "full frame ok in prefix test");
        } else {
            check(!result.ok(), "partial frame must not be Ok");
        }
    }

    auto ether = wrap_ethernet(frame, 0x8863);
    EthernetParseOptions opts;
    opts.vlan_mode = VlanMode::QinQ;
    for (std::size_t len = 0; len <= ether.size(); ++len) {
        ParseResult result =
            parse_ethernet(std::span(ether.data(), len), opts);
        if (len == ether.size()) {
            check(result.ok(), "full ethernet frame ok in prefix test");
        } else {
            check(!result.ok(), "partial ethernet frame must not be Ok");
        }
    }
}

// Same logic exercised at compile time.
constexpr bool compile_time_parse() {
    constexpr uint8_t wire[] = {
        0x11, 0x09, 0x00, 0x00, 0x00, 0x10,  // PADI, SID 0, Length 16
        0x01, 0x01, 0x00, 0x00,              // Service-Name, len 0
        0x01, 0x03, 0x00, 0x04,              // Host-Uniq, len 4
        0xCA, 0xFE, 0xBA, 0xBE,
        0x00, 0x00, 0x00, 0x00};             // End-Of-List
    ParseResult result = parse_pppoe(std::span(wire));
    return result.ok() && result.packet.tag_count == 2 &&
           result.packet.host_uniq.size() == 4 &&
           result.packet.host_uniq[0] == 0xCA &&
           parse_pppoe(std::span(wire, 5)).status ==
               Status::TruncatedHeader;
}

static_assert(compile_time_parse(), "constexpr PPPoE parsing failed");

void test_constexpr_parsing() {
    check(compile_time_parse(), "constexpr parse helper");
}

}  // namespace

int main() {
    test_header_validation();
    test_session_id_constraints();
    test_length_closure();
    test_host_uniq_and_cookie_limits();
    test_valid_frames_and_views();
    test_ethernet_framing();
    test_all_prefixes();
    test_constexpr_parsing();
    std::printf("test_parser: %d checks passed\n", g_checks);
}
