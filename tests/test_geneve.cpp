#include "geneve/geneve.hpp"

#include <algorithm>
#include <cstdint>
#include <initializer_list>
#include <iostream>
#include <iomanip>
#include <sstream>
#include <string>
#include <vector>

using namespace geneve;

namespace {

int g_failures = 0;
std::string g_current_test;

void recordFailure(const char* file, int line, const std::string& message) {
    std::cerr << "FAIL " << file << ':' << line << " [" << g_current_test
              << "] " << message << '\n';
    ++g_failures;
}

void checkTrue(bool condition, const char* expression, const char* file,
                int line) {
    if (!condition) {
        recordFailure(file, line, std::string("check failed: ") + expression);
    }
}

std::string reportValue(const std::vector<std::uint8_t>& value) {
    std::ostringstream stream;
    stream << '[' << std::hex << std::setfill('0');
    for (std::size_t index = 0; index < value.size(); ++index) {
        if (index != 0) {
            stream << ' ';
        }
        stream << std::setw(2) << static_cast<unsigned int>(value[index]);
    }
    stream << ']';
    return stream.str();
}

template <typename Value>
std::string reportValue(const Value& value) {
    std::ostringstream stream;
    stream << value;
    return stream.str();
}

template <typename Actual, typename Expected>
void checkEqual(const Actual& actual, const Expected& expected,
                const char* expression, const char* file, int line) {
    if (!(actual == expected)) {
        std::ostringstream stream;
        stream << expression << " failed; expected=" << reportValue(expected)
               << " actual=" << reportValue(actual);
        recordFailure(file, line, stream.str());
    }
}

#define CHECK(condition) \
    ::checkTrue(static_cast<bool>(condition), #condition, __FILE__, __LINE__)

#define CHECK_EQ(actual, expected) \
    ::checkEqual((actual), (expected), #actual " == " #expected, __FILE__, __LINE__)

std::vector<std::uint8_t> bytes(std::initializer_list<unsigned int> values) {
    std::vector<std::uint8_t> result;
    result.reserve(values.size());
    for (unsigned int value : values) {
        result.push_back(static_cast<std::uint8_t>(value));
    }
    return result;
}

std::vector<std::uint8_t> makeRawHeader(std::uint8_t option_words, bool oam,
                                        bool critical,
                                        std::uint16_t protocol_type,
                                        std::uint32_t vni) {
    std::vector<std::uint8_t> packet(kFixedHeaderSize, 0);
    packet[0] = static_cast<std::uint8_t>(option_words & 0x3Fu);
    packet[1] = static_cast<std::uint8_t>((oam ? 0x80u : 0) |
                                           (critical ? 0x40u : 0));
    packet[2] = static_cast<std::uint8_t>(protocol_type >> 8);
    packet[3] = static_cast<std::uint8_t>(protocol_type & 0xFFu);
    packet[4] = static_cast<std::uint8_t>((vni >> 16) & 0xFFu);
    packet[5] = static_cast<std::uint8_t>((vni >> 8) & 0xFFu);
    packet[6] = static_cast<std::uint8_t>(vni & 0xFFu);
    packet[7] = 0;
    return packet;
}

void appendRawTlv(std::vector<std::uint8_t>& packet,
                  std::uint16_t option_class, std::uint8_t type_byte,
                  std::uint8_t length_units,
                  const std::vector<std::uint8_t>& data) {
    CHECK_EQ(data.size(), static_cast<std::size_t>(length_units) * 4u);
    packet.push_back(static_cast<std::uint8_t>(option_class >> 8));
    packet.push_back(static_cast<std::uint8_t>(option_class & 0xFFu));
    packet.push_back(type_byte);
    packet.push_back(static_cast<std::uint8_t>(length_units & 0x1Fu));
    packet.insert(packet.end(), data.begin(), data.end());
}

void testFixedHeaderAndZeroLengthOption() {
    g_current_test = "fixed header and zero-length option";

    std::vector<std::uint8_t> packet =
        makeRawHeader(1, false, false, 0x0800, 0x112233);
    appendRawTlv(packet, 0x0102, 0x00, 0, {});
    packet.insert(packet.end(), {0x45, 0x00, 0x00, 0x1C});

    const ParseResult parsed = parseGeneve(packet);
    CHECK_EQ(parsed.status, GENEVE_OK);
    CHECK(parsed);
    CHECK_EQ(parsed.packet.header.version, 0);
    CHECK_EQ(parsed.packet.header.option_length_words, 1);
    CHECK(!parsed.packet.header.oam);
    CHECK(!parsed.packet.header.critical);
    CHECK_EQ(parsed.packet.header.protocol_type, 0x0800);
    CHECK_EQ(parsed.packet.header.vni, 0x112233u);
    CHECK_EQ(parsed.packet.options.size(), 1u);
    CHECK_EQ(parsed.packet.payload.size(), 4u);

    const GeneveOption& option = parsed.packet.options.front();
    CHECK_EQ(option.option_class, 0x0102);
    CHECK_EQ(option.type_code, 0x00);
    CHECK(!option.critical);
    CHECK_EQ(option.wireType(), 0x00);
    CHECK_EQ(option.lengthUnits(), 0);
    CHECK(option.data.empty());

    const EncodeResult encoded = encodeGeneve(parsed.packet);
    CHECK_EQ(encoded.status, GENEVE_OK);
    CHECK(encoded.bytes == packet);

    FlowMatcher matcher;
    FlowMatch criteria;
    criteria.setVni(0x112233);
    criteria.addTlv(TlvMaskMatch{0x0102, 0xFFFF, 0x00, 0xFF, 0, 0, {}, {}});
    const RuleId rule = matcher.addRule(criteria);
    const MatchResult match = matcher.match(parsed.packet);
    CHECK_EQ(match.status, GENEVE_OK);
    CHECK_EQ(match.rule_id, rule);
    CHECK_EQ(match.hits.size(), 1u);
    CHECK_EQ(match.hits.front().option_index, 0u);
}

void testMalformedPackets() {
    g_current_test = "malformed packet interception";

    std::vector<std::uint8_t> bad_version = makeRawHeader(0, false, false,
                                                            0x0800, 1);
    bad_version[0] = 0x40;
    CHECK_EQ(parseGeneve(bad_version).status, ERR_BAD_VERSION);

    std::vector<std::uint8_t> truncated =
        makeRawHeader(2, false, false, 0x0800, 1);
    truncated.resize(kFixedHeaderSize + 3);
    CHECK_EQ(parseGeneve(truncated).status, ERR_TRUNCATED_PACKET);

    std::vector<std::uint8_t> short_fixed_header =
        makeRawHeader(0, false, false, 0x0800, 1);
    short_fixed_header.resize(kFixedHeaderSize - 1);
    CHECK_EQ(parseGeneve(short_fixed_header).status, ERR_TRUNCATED_PACKET);

    std::vector<std::uint8_t> tlv_overrun =
        makeRawHeader(1, false, false, 0x0800, 1);
    appendRawTlv(tlv_overrun, 0x1234, 0x01, 2, bytes({0xAA, 0xAA, 0xAA,
                                                     0xAA, 0xAA, 0xAA,
                                                     0xAA, 0xAA}));
    CHECK_EQ(parseGeneve(tlv_overrun).status,
             ERR_TLV_LENGTH_OUT_OF_BOUNDS);

    std::vector<std::uint8_t> tlv_header_overrun =
        makeRawHeader(1, false, false, 0x0800, 1);
    tlv_header_overrun.resize(kFixedHeaderSize + 2);
    CHECK_EQ(parseGeneve(tlv_header_overrun).status,
             ERR_TRUNCATED_PACKET);

    GenevePacket oversized;
    GeneveOption first;
    first.option_class = 1;
    first.type_code = 1;
    first.data.assign(kMaxOptionDataBytes, 1);
    GeneveOption second = first;
    oversized.options.push_back(first);
    oversized.options.push_back(second);
    CHECK_EQ(encodeGeneve(oversized).status, ERR_ENCODE_OVERFLOW);
}

void testCriticalFlagContradiction() {
    g_current_test = "C-bit outer flag contradiction";

    std::vector<std::uint8_t> inner_critical_outer_clear =
        makeRawHeader(1, false, false, 0x0800, 7);
    appendRawTlv(inner_critical_outer_clear, 0x0100, 0x85, 0, {});
    CHECK_EQ(parseGeneve(inner_critical_outer_clear).status,
             ERR_CRITICAL_FLAG_MISMATCH);

    std::vector<std::uint8_t> outer_critical_without_critical_option =
        makeRawHeader(1, true, true, 0x0800, 7);
    appendRawTlv(outer_critical_without_critical_option, 0x0100, 0x05, 0, {});
    CHECK_EQ(parseGeneve(outer_critical_without_critical_option).status,
             ERR_CRITICAL_FLAG_MISMATCH);
}

void testRegistryUnknownCriticalAndSkip() {
    g_current_test = "registry mapping and unknown option policy";

    OptionRegistry registry;
    const SlotId known_zero =
        registry.registerOption(0x0100, 0x01, 0, true);
    const SlotId known_data =
        registry.registerOptionDataLength(0x0200, 0x02, 8);

    CHECK_EQ(known_zero, 0u);
    CHECK_EQ(known_data, 1u);
    CHECK_EQ(sizeof(MetadataSlot), kMetadataSlotSize);
    CHECK(registry.binding(known_zero) != nullptr);
    CHECK_EQ(registry.binding(known_data)->key.expected_length_units, 2);
    CHECK_EQ(registry.binding(known_data)->key.expectedDataLength(), 8u);

    OptionBinding* slot = registry.mutableBinding(known_zero);
    CHECK(slot != nullptr);
    slot->metadata[kMetadataSlotSize - 1] = 0x7E;
    CHECK_EQ(slot->metadata[kMetadataSlotSize - 1], 0x7E);

    std::vector<std::uint8_t> packet =
        makeRawHeader(2, false, true, 0x0800, 0x99);
    appendRawTlv(packet, 0x0100, 0x81, 0, {});
    appendRawTlv(packet, 0x0300, 0x02, 0, {});

    const ParseResult parsed = parseGeneve(packet, &registry);
    CHECK_EQ(parsed.status, GENEVE_OK);
    CHECK_EQ(parsed.packet.options.size(), 2u);
    CHECK_EQ(parsed.packet.options[0].slot_id, known_zero);
    CHECK_EQ(parsed.packet.options[1].slot_id, kInvalidSlot);
    CHECK(!parsed.packet.options[1].critical);

    std::vector<std::uint8_t> unknown_critical =
        makeRawHeader(2, false, true, 0x0800, 0x99);
    appendRawTlv(unknown_critical, 0x0100, 0x81, 0, {});
    appendRawTlv(unknown_critical, 0x0400, 0x82, 0, {});
    CHECK_EQ(parseGeneve(unknown_critical, &registry).status,
             ERR_UNKNOWN_CRITICAL_OPT);

    std::vector<std::uint8_t> unknown_noncritical =
        makeRawHeader(2, false, false, 0x0800, 0x99);
    appendRawTlv(unknown_noncritical, 0x0400, 0x02, 1,
                 bytes({1, 2, 3, 4}));
    const ParseResult skipped = parseGeneve(unknown_noncritical, &registry);
    CHECK_EQ(skipped.status, GENEVE_OK);
    CHECK_EQ(skipped.packet.options.size(), 1u);
    CHECK_EQ(skipped.packet.options[0].data, bytes({1, 2, 3, 4}));
}

void testFull252ByteOptionArea() {
    g_current_test = "252-byte full option area";

    GenevePacket full;
    full.header.oam = true;
    full.header.protocol_type = 0x86DD;
    full.header.vni = kVniMask;

    GeneveOption maximum_data_option;
    maximum_data_option.option_class = 0x0100;
    maximum_data_option.type_code = 7;
    maximum_data_option.critical = true;
    maximum_data_option.data.assign(kMaxOptionDataBytes, 0x5A);
    full.options.push_back(maximum_data_option);

    for (unsigned int index = 0; index < 31; ++index) {
        GeneveOption zero_option;
        zero_option.option_class = static_cast<std::uint16_t>(0x0200 + index);
        zero_option.type_code = static_cast<std::uint8_t>(index);
        zero_option.critical = false;
        full.options.push_back(zero_option);
    }

    std::size_t option_bytes = 0;
    for (const GeneveOption& option : full.options) {
        option_bytes += kOptionHeaderSize + option.data.size();
    }
    CHECK_EQ(option_bytes, kMaxOptionBytes);

    const EncodeResult encoded = encodeGeneve(full);
    CHECK_EQ(encoded.status, GENEVE_OK);
    CHECK_EQ(encoded.bytes.size(), kFixedHeaderSize + kMaxOptionBytes);
    CHECK_EQ(encoded.bytes[0] >> 6, 0);
    CHECK_EQ(encoded.bytes[0] & 0x3Fu, kMaxOptionLengthWords);
    CHECK((encoded.bytes[1] & 0x80u) != 0);
    CHECK((encoded.bytes[1] & 0x40u) != 0);
    CHECK_EQ(encoded.bytes[2], 0x86);
    CHECK_EQ(encoded.bytes[3], 0xDD);
    CHECK_EQ(encoded.bytes[4], 0xFF);
    CHECK_EQ(encoded.bytes[5], 0xFF);
    CHECK_EQ(encoded.bytes[6], 0xFF);
    CHECK_EQ(encoded.bytes[7], 0);

    const ParseResult parsed = parseGeneve(encoded.bytes);
    CHECK_EQ(parsed.status, GENEVE_OK);
    CHECK_EQ(parsed.packet.header.option_length_words,
             kMaxOptionLengthWords);
    CHECK_EQ(parsed.packet.options.size(), 32u);
    CHECK_EQ(parsed.packet.options.front().data.size(), kMaxOptionDataBytes);
    CHECK(std::all_of(parsed.packet.options.front().data.begin(),
                      parsed.packet.options.front().data.end(),
                      [](std::uint8_t value) { return value == 0x5A; }));
    CHECK_EQ(parsed.packet.options.back().lengthUnits(), 0);

    const EncodeResult reencoded = encodeGeneve(parsed.packet);
    CHECK_EQ(reencoded.status, GENEVE_OK);
    CHECK(reencoded.bytes == encoded.bytes);
}

void testOrderIndependentMaskedMatching() {
    g_current_test = "order-independent class/type/mask matching";

    GenevePacket packet;
    packet.header.vni = 42;
    packet.header.protocol_type = 0x0800;
    packet.options = {
        GeneveOption{0x0100, 0x10, false, bytes({0x11, 0x22, 0x33, 0x44})},
        GeneveOption{0x0200, 0x20, false, bytes({0xAA, 0xBB, 0xCC, 0xDD})},
        GeneveOption{0x0100, 0x11, false,
                     bytes({0x01, 0x02, 0x03, 0x04})},
    };

    const std::vector<std::uint8_t> encoded = encodeGeneve(packet).bytes;
    const ParseResult parsed = parseGeneve(encoded);
    CHECK_EQ(parsed.status, GENEVE_OK);

    FlowMatch criteria;
    criteria.setVni(42);
    criteria.setOam(false);

    TlvMaskMatch masked_second;
    masked_second.option_class = 0x0200;
    masked_second.type = 0x20;
    masked_second.data = bytes({0xAA, 0x00, 0xCC, 0x00});
    masked_second.data_mask = bytes({0xFF, 0x00, 0xFF, 0x00});
    criteria.addTlv(masked_second);

    TlvMaskMatch exact_first;
    exact_first.option_class = 0x0100;
    exact_first.type = 0x10;
    exact_first.data = bytes({0x11, 0x22, 0x33, 0x44});
    criteria.addTlv(exact_first);

    TlvMaskMatch third;
    third.option_class = 0x0100;
    third.type = 0x11;
    third.length_mask = 0x1F;
    third.length_units = 1;
    criteria.addTlv(third);

    FlowMatcher matcher;
    const RuleId rule_id = matcher.addRule(criteria, {}, 10);

    std::vector<std::size_t> order = {0, 1, 2};
    do {
        GenevePacket shuffled;
        shuffled.header = packet.header;
        for (std::size_t index : order) {
            shuffled.options.push_back(packet.options[index]);
        }
        const EncodeResult shuffled_encoded = encodeGeneve(shuffled);
        CHECK_EQ(shuffled_encoded.status, GENEVE_OK);
        const ParseResult shuffled_parsed =
            parseGeneve(shuffled_encoded.bytes);
        CHECK_EQ(shuffled_parsed.status, GENEVE_OK);
        const MatchResult match = matcher.match(shuffled_parsed.packet);
        CHECK_EQ(match.status, GENEVE_OK);
        CHECK_EQ(match.rule_id, rule_id);
        CHECK_EQ(match.hits.size(), 3u);
    } while (std::next_permutation(order.begin(), order.end()));

    FlowMatch wrong_mask = criteria;
    wrong_mask.tlvs[0].data[0] = 0xAB;
    FlowMatcher wrong_mask_matcher;
    wrong_mask_matcher.addRule(wrong_mask);
    CHECK_EQ(wrong_mask_matcher.match(parsed.packet).status, ERR_NO_MATCH);

    FlowMatch wrong_vni = criteria;
    wrong_vni.vni = 43;
    FlowMatcher wrong_vni_matcher;
    wrong_vni_matcher.addRule(wrong_vni);
    CHECK_EQ(wrong_vni_matcher.match(parsed.packet).status, ERR_NO_MATCH);

    FlowMatch wrong_oam = criteria;
    wrong_oam.oam = true;
    FlowMatcher wrong_oam_matcher;
    wrong_oam_matcher.addRule(wrong_oam);
    CHECK_EQ(wrong_oam_matcher.match(parsed.packet).status, ERR_NO_MATCH);

    TlvMaskMatch type_code_ignores_critical;
    type_code_ignores_critical.option_class = 0x0100;
    type_code_ignores_critical.type = 0x10;
    type_code_ignores_critical.type_mask = 0x7F;
    CHECK(FlowMatcher::tlvMatches(packet.options[0],
                                 type_code_ignores_critical));
    GeneveOption critical_variant = packet.options[0];
    critical_variant.critical = true;
    CHECK(FlowMatcher::tlvMatches(critical_variant,
                                 type_code_ignores_critical));
}

void testRewriteAndRepackRoundTrip() {
    g_current_test = "option rewrite and repack round trip";

    GenevePacket original;
    original.header.vni = 0xABCDEF;
    original.header.protocol_type = 0x1234;
    original.header.oam = true;
    original.options = {
        GeneveOption{0x0100, 0x01, false, bytes({1, 2, 3, 4})},
        GeneveOption{0x0200, 0x02, false, {}},
        GeneveOption{0x0100, 0x03, false,
                     bytes({9, 8, 7, 6, 5, 4, 3, 2})},
    };

    const EncodeResult original_encoded = encodeGeneve(original);
    CHECK_EQ(original_encoded.status, GENEVE_OK);

    ParseResult original_parsed = parseGeneve(original_encoded.bytes);
    CHECK_EQ(original_parsed.status, GENEVE_OK);
    const EncodeResult original_roundtrip =
        encodeGeneve(original_parsed.packet);
    CHECK_EQ(original_roundtrip.status, GENEVE_OK);
    CHECK(original_roundtrip.bytes == original_encoded.bytes);

    RewritePlan rewrite;
    rewrite.vni = 0x123456;
    rewrite.options.push_back(OptionRewriteAction::replaceData(
        0x0100, 0x01, bytes({0xDE, 0xAD, 0xBE, 0xEF})));
    rewrite.options.push_back(OptionRewriteAction::replaceData(
        0x0100, 0x03, bytes({1, 2, 3, 4})));

    CHECK_EQ(applyGeneveRewrite(original_parsed.packet, rewrite),
             GENEVE_OK);

    const EncodeResult rewritten = encodeGeneve(original_parsed.packet);
    CHECK_EQ(rewritten.status, GENEVE_OK);
    CHECK_EQ(rewritten.bytes.size(), 28u);
    CHECK_EQ(rewritten.bytes[0] & 0x3Fu, 5u);
    CHECK_EQ(rewritten.bytes[4], 0x12);
    CHECK_EQ(rewritten.bytes[5], 0x34);
    CHECK_EQ(rewritten.bytes[6], 0x56);

    const ParseResult rewritten_parsed = parseGeneve(rewritten.bytes);
    CHECK_EQ(rewritten_parsed.status, GENEVE_OK);
    CHECK_EQ(rewritten_parsed.packet.header.vni, 0x123456u);
    CHECK_EQ(rewritten_parsed.packet.options.size(), 3u);
    CHECK_EQ(rewritten_parsed.packet.options[0].data,
             bytes({0xDE, 0xAD, 0xBE, 0xEF}));
    CHECK_EQ(rewritten_parsed.packet.options[2].data,
             bytes({1, 2, 3, 4}));

    const EncodeResult rewritten_roundtrip =
        encodeGeneve(rewritten_parsed.packet);
    CHECK_EQ(rewritten_roundtrip.status, GENEVE_OK);
    CHECK(rewritten_roundtrip.bytes == rewritten.bytes);

    ParseResult add_remove_source = parseGeneve(original_encoded.bytes);
    RewritePlan add_remove;
    add_remove.options.push_back(
        OptionRewriteAction::removeOption(0x0200, 0x02));
    add_remove.options.push_back(OptionRewriteAction::addOption(
        0x0300, 0x09, false, bytes({0x77, 0x88, 0x99, 0xAA})));
    CHECK_EQ(applyGeneveRewrite(add_remove_source.packet, add_remove),
             GENEVE_OK);
    const EncodeResult add_remove_encoded =
        encodeGeneve(add_remove_source.packet);
    CHECK_EQ(add_remove_encoded.status, GENEVE_OK);
    const ParseResult add_remove_parsed =
        parseGeneve(add_remove_encoded.bytes);
    CHECK_EQ(add_remove_parsed.status, GENEVE_OK);
    CHECK_EQ(add_remove_parsed.packet.options.size(), 3u);
    CHECK_EQ(add_remove_parsed.packet.options[2].option_class, 0x0300);
    CHECK_EQ(add_remove_parsed.packet.options[2].type_code, 0x09);
    CHECK_EQ(add_remove_parsed.packet.options[2].data,
             bytes({0x77, 0x88, 0x99, 0xAA}));

    GenevePacket missing_target;
    RewritePlan missing_plan;
    missing_plan.options.push_back(OptionRewriteAction::replaceData(
        0x9999, 0x01, bytes({1, 2, 3, 4})));
    CHECK_EQ(applyGeneveRewrite(missing_target, missing_plan),
             ERR_REWRITE_TARGET_NOT_FOUND);

    GenevePacket bad_length_target;
    bad_length_target.options.push_back(
        GeneveOption{0x0100, 0x01, false, bytes({1, 2, 3, 4})});
    RewritePlan bad_length_plan;
    bad_length_plan.options.push_back(OptionRewriteAction::replaceData(
        0x0100, 0x01, bytes({1, 2, 3})));
    CHECK_EQ(applyGeneveRewrite(bad_length_target, bad_length_plan),
             ERR_INVALID_OPTION_LENGTH);
}

void testOffloadEngineEndToEnd() {
    g_current_test = "offload engine parse match rewrite encode";

    OffloadEngine engine;
    const SlotId slot = engine.registerOption(0x0100, 0x10, 1);
    CHECK_EQ(slot, 0u);

    FlowMatch criteria;
    criteria.setVni(42);
    criteria.setOam(false);
    TlvMaskMatch target;
    target.option_class = 0x0100;
    target.type = 0x10;
    target.data = bytes({0x11, 0x22, 0x33, 0x44});
    criteria.addTlv(target);

    RewritePlan rewrite;
    rewrite.options.push_back(OptionRewriteAction::replaceData(
        0x0100, 0x10, bytes({0xFF, 0xFF, 0xFF, 0xFF})));

    const AddRuleResult add_rule = engine.addRule(criteria, rewrite, 5);
    CHECK_EQ(add_rule.status, GENEVE_OK);
    CHECK_EQ(add_rule.rule_id, 0u);

    GenevePacket input_packet;
    input_packet.header.vni = 42;
    input_packet.header.protocol_type = 0x0800;
    input_packet.options.push_back(
        GeneveOption{0x0100, 0x10, false, bytes({0x11, 0x22, 0x33, 0x44})});
    input_packet.options.push_back(
        GeneveOption{0x0500, 0x07, false, bytes({1, 2, 3, 4})});
    const std::vector<std::uint8_t> input = encodeGeneve(input_packet).bytes;

    const ProcessResult result = engine.process(input);
    CHECK_EQ(result.status, GENEVE_OK);
    CHECK_EQ(result.match.status, GENEVE_OK);
    CHECK_EQ(result.match.rule_id, 0u);
    CHECK_EQ(result.match.hits.size(), 1u);
    CHECK_EQ(result.match.hits.front().slot_id, slot);
    CHECK(!result.output.empty());

    const ParseResult output = parseGeneve(result.output, &engine.registry());
    CHECK_EQ(output.status, GENEVE_OK);
    CHECK_EQ(output.packet.options.size(), 2u);
    CHECK_EQ(output.packet.options[0].data,
             bytes({0xFF, 0xFF, 0xFF, 0xFF}));
    CHECK_EQ(output.packet.options[1].option_class, 0x0500);

    GenevePacket unknown_critical_packet;
    unknown_critical_packet.header.vni = 42;
    unknown_critical_packet.options.push_back(
        GeneveOption{0x9999, 0x01, true, {}});
    const std::vector<std::uint8_t> drop_input =
        encodeGeneve(unknown_critical_packet).bytes;
    CHECK_EQ(engine.process(drop_input).status,
             ERR_UNKNOWN_CRITICAL_OPT);

    GenevePacket no_match_packet;
    no_match_packet.header.vni = 999;
    no_match_packet.options.push_back(
        GeneveOption{0x0500, 0x07, false, bytes({1, 2, 3, 4})});
    const std::vector<std::uint8_t> no_match_input =
        encodeGeneve(no_match_packet).bytes;
    CHECK_EQ(engine.process(no_match_input).status, ERR_NO_MATCH);
}

}  // namespace

int main() {
    testFixedHeaderAndZeroLengthOption();
    testMalformedPackets();
    testCriticalFlagContradiction();
    testRegistryUnknownCriticalAndSkip();
    testFull252ByteOptionArea();
    testOrderIndependentMaskedMatching();
    testRewriteAndRepackRoundTrip();
    testOffloadEngineEndToEnd();

    if (g_failures == 0) {
        std::cout << "geneve tests passed\n";
        return 0;
    }
    std::cerr << g_failures << " geneve test check(s) failed\n";
    return 1;
}
