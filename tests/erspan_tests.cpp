#include "erspan/erspan.hpp"

#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace {

int failures = 0;

void check(bool condition, const char* expression, int line) {
    if (!condition) {
        ++failures;
        std::cerr << "FAIL line " << line << ": " << expression << '\n';
    }
}

#define CHECK(expression) check((expression), #expression, __LINE__)

std::uint16_t read_be16(const std::uint8_t* data) {
    return static_cast<std::uint16_t>(
        (static_cast<std::uint16_t>(data[0]) << 8U) |
        static_cast<std::uint16_t>(data[1]));
}

std::uint32_t read_be32(const std::uint8_t* data) {
    return (static_cast<std::uint32_t>(data[0]) << 24U) |
           (static_cast<std::uint32_t>(data[1]) << 16U) |
           (static_cast<std::uint32_t>(data[2]) << 8U) |
           static_cast<std::uint32_t>(data[3]);
}

erspan::Bytes ethernet_payload(std::uint8_t tag) {
    return {0x00U, 0x11U, 0x22U, 0x33U, 0x44U, tag,
            0x08U, 0x00U, 0x45U, 0x00U, tag};
}

void test_type_ii_bit_layout_and_roundtrip() {
    erspan::Packet packet;
    packet.gre.sequence_present = true;
    packet.gre.sequence_number = 0x01020304U;
    erspan::TypeIIHeader header;
    header.vlan = 0x0ABCU;
    header.cos = 5U;
    header.encap = 2U;
    header.truncated = true;
    header.session_id = 0x2AAU;
    header.index = 0x54321U;
    header.reserved = 0x0ABCU;
    packet.type_ii = header;
    packet.payload = ethernet_payload(0x5AU);

    const erspan::Bytes encoded = erspan::encode(packet);
    CHECK(encoded.size() == 4U + 4U + 8U + packet.payload.size());
    CHECK(read_be16(encoded.data()) == 0x1000U);
    CHECK(read_be16(encoded.data() + 2U) == erspan::kGreProtocolTypeII);
    CHECK(read_be32(encoded.data() + 4U) == 0x01020304U);
    CHECK(read_be32(encoded.data() + 8U) == 0x1ABCB6AAU);
    CHECK(read_be32(encoded.data() + 12U) == 0xABC54321U);

    const erspan::DecodeResult decoded = erspan::decode(encoded);
    CHECK(decoded.ok());
    if (decoded.ok()) {
        CHECK(decoded.packet->gre.sequence_number == 0x01020304U);
        CHECK(decoded.packet->type_ii.has_value());
        CHECK(!decoded.packet->type_iii.has_value());
        CHECK(decoded.packet->type_ii->vlan == 0x0ABCU);
        CHECK(decoded.packet->type_ii->cos == 5U);
        CHECK(decoded.packet->type_ii->encap == 2U);
        CHECK(decoded.packet->type_ii->truncated);
        CHECK(decoded.packet->type_ii->session_id == 0x2AAU);
        CHECK(decoded.packet->type_ii->index == 0x54321U);
        CHECK(decoded.packet->type_ii->reserved == 0x0ABCU);
        CHECK(decoded.packet->payload == packet.payload);
    }
}

void test_gre_checksum_key_and_sequence() {
    erspan::Packet packet;
    packet.gre.checksum_present = true;
    packet.gre.key_present = true;
    packet.gre.sequence_present = true;
    packet.gre.key = 0x11223344U;
    packet.gre.sequence_number = 0xAABBCCDDU;
    erspan::TypeIIHeader header;
    header.vlan = 7U;
    header.cos = 3U;
    header.session_id = 9U;
    packet.type_ii = header;
    packet.payload = ethernet_payload(0x33U);

    const erspan::Bytes encoded = erspan::encode(packet);
    CHECK(encoded.size() == 4U + 4U + 4U + 4U + 8U + packet.payload.size());
    CHECK(read_be16(encoded.data()) == 0xB000U);
    CHECK(read_be16(encoded.data() + 2U) == erspan::kGreProtocolTypeII);
    CHECK(read_be16(encoded.data() + 4U) != 0U);
    CHECK(read_be16(encoded.data() + 6U) == 0U);
    CHECK(read_be32(encoded.data() + 8U) == 0x11223344U);
    CHECK(read_be32(encoded.data() + 12U) == 0xAABBCCDDU);

    const erspan::DecodeResult decoded = erspan::decode(encoded);
    CHECK(decoded.ok());
    if (decoded.ok()) {
        CHECK(decoded.packet->gre.checksum_present);
        CHECK(decoded.packet->gre.key_present);
        CHECK(decoded.packet->gre.sequence_present);
        CHECK(decoded.packet->gre.key == 0x11223344U);
        CHECK(decoded.packet->gre.sequence_number == 0xAABBCCDDU);
    }

    erspan::Bytes corrupted = encoded;
    corrupted.back() ^= 0x01U;
    const erspan::DecodeResult bad = erspan::decode(corrupted);
    CHECK(!bad.ok());
    CHECK(bad.error == erspan::DecodeError::BadGreChecksum);
}

void test_type_iii_without_subheader() {
    erspan::Packet packet;
    packet.gre.sequence_present = true;
    packet.gre.sequence_number = 0x55667788U;
    erspan::TypeIIIHeader header;
    header.vlan = 0x0123U;
    header.cos = 5U;
    header.bso = erspan::BsoIntegrity::Incomplete;
    header.truncated = true;
    header.session_id = 0x155U;
    header.timestamp = 0x01020304U;
    header.sgt = 0xABCDU;
    header.p = true;
    header.ft = 2U;
    header.hw_id = 0x2AU;
    header.direction = erspan::Direction::Egress;
    header.gra = erspan::TimestampGranularity::HundredMicroseconds;
    header.o = false;
    packet.type_iii = header;
    packet.payload = ethernet_payload(0x77U);

    const erspan::Bytes encoded = erspan::encode(packet);
    CHECK(encoded.size() == 4U + 4U + 12U + packet.payload.size());
    CHECK(read_be16(encoded.data()) == 0x1000U);
    CHECK(read_be16(encoded.data() + 2U) == erspan::kGreProtocolTypeIII);
    CHECK(read_be32(encoded.data() + 8U) == 0x2123BD55U);
    CHECK(read_be32(encoded.data() + 12U) == 0x01020304U);
    CHECK(read_be32(encoded.data() + 16U) == 0xABCD8AA8U);

    const erspan::DecodeResult decoded = erspan::decode(encoded);
    CHECK(decoded.ok());
    if (decoded.ok()) {
        CHECK(decoded.packet->type_iii.has_value());
        CHECK(!decoded.packet->type_ii.has_value());
        CHECK(!decoded.packet->platform.has_value());
        CHECK(decoded.packet->type_iii->vlan == 0x0123U);
        CHECK(decoded.packet->type_iii->cos == 5U);
        CHECK(decoded.packet->type_iii->bso ==
              erspan::BsoIntegrity::Incomplete);
        CHECK(decoded.packet->type_iii->truncated);
        CHECK(decoded.packet->type_iii->session_id == 0x155U);
        CHECK(decoded.packet->type_iii->timestamp == 0x01020304U);
        CHECK(decoded.packet->type_iii->sgt == 0xABCDU);
        CHECK(decoded.packet->type_iii->p);
        CHECK(decoded.packet->type_iii->ft == 2U);
        CHECK(decoded.packet->type_iii->hw_id == 0x2AU);
        CHECK(decoded.packet->type_iii->direction ==
              erspan::Direction::Egress);
        CHECK(decoded.packet->type_iii->gra ==
              erspan::TimestampGranularity::HundredMicroseconds);
        CHECK(!decoded.packet->type_iii->o);
        CHECK(decoded.packet->payload == packet.payload);
    }
}

void test_type_iii_with_subheader() {
    erspan::Packet packet;
    packet.gre.checksum_present = true;
    packet.gre.sequence_present = true;
    packet.gre.sequence_number = 0x01020304U;
    erspan::TypeIIIHeader header;
    header.vlan = 0x0123U;
    header.cos = 5U;
    header.bso = erspan::BsoIntegrity::Incomplete;
    header.truncated = true;
    header.session_id = 0x155U;
    header.timestamp = 0x01020304U;
    header.sgt = 0xABCDU;
    header.p = true;
    header.ft = 2U;
    header.hw_id = 0x2AU;
    header.direction = erspan::Direction::Egress;
    header.gra = erspan::TimestampGranularity::Ieee1588;
    header.o = true;
    packet.type_iii = header;

    erspan::PlatformSubheader platform;
    platform.platform_id = 3U;
    platform.timestamp_upper = 0x11223344U;
    platform.platform_specific = 0x02ABCDEU;
    packet.platform = platform;
    packet.payload = ethernet_payload(0x99U);

    const erspan::Bytes encoded = erspan::encode(packet);
    CHECK(encoded.size() == 4U + 4U + 4U + 12U + 8U + packet.payload.size());
    CHECK(read_be16(encoded.data()) == 0x9000U);
    CHECK(read_be32(encoded.data() + 12U) == 0x2123BD55U);
    CHECK(read_be32(encoded.data() + 16U) == 0x01020304U);
    CHECK(read_be32(encoded.data() + 20U) == 0xABCD8AADU);
    CHECK(read_be32(encoded.data() + 24U) == 0x0C4488CDU);
    CHECK(read_be32(encoded.data() + 28U) == 0x102ABCDEU);

    const erspan::DecodeResult decoded = erspan::decode(encoded);
    CHECK(decoded.ok());
    if (decoded.ok()) {
        CHECK(decoded.packet->type_iii->o);
        CHECK(decoded.packet->platform.has_value());
        CHECK(decoded.packet->platform->platform_id == 3U);
        CHECK(decoded.packet->platform->timestamp_upper == 0x11223344U);
        CHECK(decoded.packet->platform->platform_specific == 0x02ABCDEU);
        CHECK(decoded.packet->payload == packet.payload);
    }

    const auto raw = erspan::PlatformSubheader::from_raw(
        platform.to_raw());
    CHECK(raw.platform_id == platform.platform_id);
    CHECK(raw.timestamp_upper == platform.timestamp_upper);
    CHECK(raw.platform_specific == platform.platform_specific);
}

void test_decode_errors() {
    const erspan::DecodeResult empty = erspan::decode(nullptr, 0U);
    CHECK(!empty.ok());
    CHECK(empty.error == erspan::DecodeError::Truncated);

    erspan::Bytes unknown_protocol = {0x00U, 0x00U, 0x08U, 0x00U};
    const erspan::DecodeResult unknown = erspan::decode(unknown_protocol);
    CHECK(!unknown.ok());
    CHECK(unknown.error == erspan::DecodeError::UnsupportedProtocol);

    erspan::Bytes routing = {0x40U, 0x00U, 0x88U, 0xBEU};
    const erspan::DecodeResult routed = erspan::decode(routing);
    CHECK(!routed.ok());
    CHECK(routed.error == erspan::DecodeError::UnsupportedGreRouting);

    erspan::Packet packet;
    packet.gre.sequence_present = true;
    erspan::TypeIIIHeader header;
    header.o = true;
    header.gra = erspan::TimestampGranularity::Ieee1588;
    packet.type_iii = header;
    erspan::PlatformSubheader platform;
    packet.platform = platform;
    erspan::Bytes encoded = erspan::encode(packet);
    encoded.resize(encoded.size() - 8U);
    const erspan::DecodeResult truncated = erspan::decode(encoded);
    CHECK(!truncated.ok());
    CHECK(truncated.error == erspan::DecodeError::Truncated);
}

void test_timestamp_normalization() {
    erspan::TimestampNormalizer normalizer;
    CHECK(normalizer.normalize(
              1U, erspan::TimestampGranularity::HundredMicroseconds) ==
          100000ULL);
    CHECK(normalizer.normalize(
              2U, erspan::TimestampGranularity::HundredMicroseconds) ==
          200000ULL);

    normalizer.reset();
    const std::uint64_t first_us = normalizer.normalize(
        0xFFFFFFF0U,
        erspan::TimestampGranularity::HundredMicroseconds).value();
    CHECK(first_us == static_cast<std::uint64_t>(0xFFFFFFF0U) * 100000ULL);
    const std::uint64_t wrapped_us = normalizer.normalize(
        0x00000010U,
        erspan::TimestampGranularity::HundredMicroseconds).value();
    CHECK(wrapped_us == 0x100000010ULL * 100000ULL);
    const std::uint64_t late_us = normalizer.normalize(
        0x0000000FU,
        erspan::TimestampGranularity::HundredMicroseconds).value();
    CHECK(late_us == (0x100000010ULL - 1ULL) * 100000ULL);

    normalizer.reset();
    const std::uint64_t first_100ns = normalizer.normalize(
        0xFFFFFFF0U,
        erspan::TimestampGranularity::HundredNanoseconds).value();
    CHECK(first_100ns == static_cast<std::uint64_t>(0xFFFFFFF0U) * 100ULL);
    const std::uint64_t wrapped_100ns = normalizer.normalize(
        0x00000010U,
        erspan::TimestampGranularity::HundredNanoseconds).value();
    CHECK(wrapped_100ns == 0x100000010ULL * 100ULL);

    erspan::TypeIIIHeader ieee_header;
    ieee_header.gra = erspan::TimestampGranularity::Ieee1588;
    ieee_header.timestamp = 123456789U;
    erspan::PlatformSubheader ieee_platform;
    ieee_platform.timestamp_upper = 0x12345678U;
    normalizer.reset();
    const std::optional<erspan::TimestampNs> ieee_value =
        normalizer.normalize(ieee_header, &ieee_platform);
    CHECK(ieee_value.has_value());
    if (ieee_value.has_value()) {
        CHECK(*ieee_value ==
              static_cast<std::uint64_t>(0x12345678U) * 1000000000ULL +
                  123456789ULL);
    }
    CHECK(!normalizer.normalize(ieee_header, nullptr).has_value());
    CHECK(erspan::ieee1588_to_ns(1U, 999999999U) == 1999999999ULL);

    ieee_header.gra = erspan::TimestampGranularity::Nanoseconds;
    CHECK(normalizer.normalize(ieee_header, &ieee_platform).value() ==
          123456789ULL);
}

void test_reorder_out_of_order_and_duplicates() {
    erspan::ReorderEngine engine;
    const erspan::IpAddress source = erspan::IpAddress::ipv4(0x0A000001U);
    const std::uint16_t session_id = 7U;

    std::vector<erspan::ReorderedFrame> output =
        engine.push(source, session_id, 1U, ethernet_payload(1U));
    CHECK(output.size() == 1U);
    CHECK(output[0].sequence_number == 1U);

    output = engine.push(source, session_id, 3U, ethernet_payload(3U));
    CHECK(output.empty());
    CHECK(engine.stats().buffered_packets == 1U);

    output = engine.push(source, session_id, 2U, ethernet_payload(2U));
    CHECK(output.size() == 2U);
    CHECK(output[0].sequence_number == 2U);
    CHECK(output[1].sequence_number == 3U);
    CHECK(output[1].payload == ethernet_payload(3U));

    output = engine.push(source, session_id, 5U, ethernet_payload(5U));
    CHECK(output.empty());
    output = engine.push(source, session_id, 4U, ethernet_payload(4U));
    CHECK(output.size() == 2U);
    CHECK(output[0].sequence_number == 4U);
    CHECK(output[1].sequence_number == 5U);

    output = engine.push(source, session_id, 2U, ethernet_payload(2U));
    CHECK(output.empty());
    output = engine.push(source, session_id, 5U, ethernet_payload(5U));
    CHECK(output.empty());

    const erspan::ReorderStats stats = engine.stats();
    CHECK(stats.received_packets == 7U);
    CHECK(stats.delivered_packets == 5U);
    CHECK(stats.duplicate_packets == 2U);
    CHECK(stats.lost_packets == 0U);
    CHECK(stats.reordered_packets == 2U);
    CHECK(stats.buffered_packets == 0U);
}

void test_reorder_holes_and_bounded_window() {
    erspan::ReorderEngine engine;
    const erspan::IpAddress source = erspan::IpAddress::ipv4(0x0A000002U);
    const std::uint16_t session_id = 11U;

    auto output = engine.push(source, session_id, 1U, ethernet_payload(1U));
    CHECK(output.size() == 1U);
    output = engine.push(source, session_id, 3U, ethernet_payload(3U));
    CHECK(output.empty());
    output = engine.flush();
    CHECK(output.size() == 1U);
    CHECK(output[0].sequence_number == 3U);

    erspan::ReorderStats stats = engine.stats();
    CHECK(stats.lost_packets == 1U);
    CHECK(stats.gap_events == 1U);

    erspan::ReorderConfig config;
    config.max_buffered_frames = 1U;
    config.max_sequence_distance = 100U;
    erspan::ReorderEngine bounded(config);
    output = bounded.push(source, session_id, 10U, ethernet_payload(10U));
    CHECK(output.size() == 1U);
    output = bounded.push(source, session_id, 12U, ethernet_payload(12U));
    CHECK(output.empty());
    output = bounded.push(source, session_id, 13U, ethernet_payload(13U));
    CHECK(output.size() == 2U);
    CHECK(output[0].sequence_number == 12U);
    CHECK(output[1].sequence_number == 13U);
    CHECK(bounded.stats().lost_packets == 1U);
    CHECK(bounded.stats().gap_events == 1U);

    erspan::ReorderConfig distance_config;
    distance_config.max_sequence_distance = 2U;
    erspan::ReorderEngine distance_limited(distance_config);
    output = distance_limited.push(
        source, session_id, 100U, ethernet_payload(100U));
    CHECK(output.size() == 1U);
    output = distance_limited.push(
        source, session_id, 105U, ethernet_payload(105U));
    CHECK(output.size() == 1U);
    CHECK(output[0].sequence_number == 105U);
    CHECK(distance_limited.stats().lost_packets == 4U);
    CHECK(distance_limited.stats().gap_events == 1U);
}

void test_reorder_sequence_wrap_and_sessions() {
    erspan::ReorderEngine engine;
    const erspan::IpAddress source = erspan::IpAddress::ipv4(0x0A000003U);
    const std::uint16_t session_id = 21U;

    auto output =
        engine.push(source, session_id, 0xFFFFFFFEU, ethernet_payload(1U));
    CHECK(output.size() == 1U);
    output = engine.push(source, session_id, 0U, ethernet_payload(3U));
    CHECK(output.empty());
    output =
        engine.push(source, session_id, 0xFFFFFFFFU, ethernet_payload(2U));
    CHECK(output.size() == 2U);
    CHECK(output[0].sequence_number == 0xFFFFFFFFU);
    CHECK(output[1].sequence_number == 0U);
    output = engine.push(source, session_id, 1U, ethernet_payload(4U));
    CHECK(output.size() == 1U);
    CHECK(output[0].sequence_number == 1U);

    output = engine.push(source, 22U, 1U, ethernet_payload(5U));
    CHECK(output.size() == 1U);
    output = engine.push(erspan::IpAddress::ipv4(0x0A000004U), 21U, 9U,
                         ethernet_payload(6U));
    CHECK(output.size() == 1U);
    CHECK(engine.stats().tracked_sessions == 3U);
}

void test_packet_push_strips_inner_payload() {
    erspan::Packet packet;
    packet.gre.sequence_present = true;
    packet.gre.sequence_number = 100U;
    erspan::TypeIIIHeader header;
    header.session_id = 55U;
    header.gra = erspan::TimestampGranularity::HundredNanoseconds;
    packet.type_iii = header;
    packet.payload = ethernet_payload(0xABU);

    const erspan::Bytes encoded = erspan::encode(packet);
    const erspan::DecodeResult decoded = erspan::decode(encoded);
    CHECK(decoded.ok());
    if (!decoded.ok()) {
        return;
    }

    erspan::ReorderEngine engine;
    const erspan::IpAddress source = erspan::IpAddress::ipv4(0xC0A80101U);
    auto output = engine.push(*decoded.packet, source, 123456ULL);
    CHECK(output.size() == 1U);
    if (!output.empty()) {
        CHECK(output[0].session.session_id == 55U);
        CHECK(output[0].sequence_number == 100U);
        CHECK(output[0].timestamp_ns == 123456ULL);
        CHECK(output[0].payload == packet.payload);
    }
}

}  // namespace

int main() {
    test_type_ii_bit_layout_and_roundtrip();
    test_gre_checksum_key_and_sequence();
    test_type_iii_without_subheader();
    test_type_iii_with_subheader();
    test_decode_errors();
    test_timestamp_normalization();
    test_reorder_out_of_order_and_duplicates();
    test_reorder_holes_and_bounded_window();
    test_reorder_sequence_wrap_and_sessions();
    test_packet_push_strips_inner_payload();

    if (failures != 0) {
        std::cerr << failures << " check(s) failed\n";
        return EXIT_FAILURE;
    }
    std::cout << "all ERSPAN tests passed\n";
    return EXIT_SUCCESS;
}
