#include "nsh/nsh_packet.hpp"

#include <cstdint>
#include <vector>

#include "test_framework.hpp"

using namespace nsh;

namespace {

std::vector<uint8_t> encode_or_fail(const NshPacket& packet) {
    auto wire = packet.encode();
    CHECK(static_cast<bool>(wire));
    return wire.value();
}

}  // namespace

NSH_TEST(codec, base_header_bit_layout) {
    NshPacket packet = NshPacket::make_md1(0x123456, 0x2A, NextProtocol::Ethernet, 0x35);
    packet.base.oam = true;
    std::vector<uint8_t> wire = encode_or_fail(packet);

    // Ver=0b00, OAM=1, U=0, TTL=0x35:
    //   byte0 = 00 | 1 | 0 | 1101 (high nibble of TTL) = 0x2D
    CHECK_EQ(wire[0], 0x2Du);
    // TTL low 2 bits = 01, Length=6 -> 01 000110 = 0x46
    CHECK_EQ(wire[1], 0x46u);
    CHECK_EQ(wire[2], 0x01u);  // MD Type 1
    CHECK_EQ(wire[3], 0x03u);  // Next Protocol Ethernet

    // Service Path Header: SPI 0x123456 + SI 0x2A.
    CHECK_EQ(wire[4], 0x12u);
    CHECK_EQ(wire[5], 0x34u);
    CHECK_EQ(wire[6], 0x56u);
    CHECK_EQ(wire[7], 0x2Au);
    CHECK_EQ(wire.size(), 24u);  // 6 words, no payload
}

NSH_TEST(codec, md1_roundtrip) {
    NshPacket packet = NshPacket::make_md1(0xABCDEF, 0x10, NextProtocol::Ipv6, 0x20);
    packet.set_fixed_context(0, 0xDEADBEEFu);
    packet.set_fixed_context(1, 0x01020304u);
    packet.set_fixed_context(2, 0xFFFFFFFFu);
    packet.set_fixed_context(3, 0x00000000u);
    packet.payload = {0xAA, 0xBB, 0xCC, 0xDD};

    std::vector<uint8_t> wire = encode_or_fail(packet);
    CHECK_EQ(wire.size(), 28u);  // 24-byte NSH + 4 payload bytes

    auto decoded = NshPacket::decode(wire);
    CHECK(static_cast<bool>(decoded));
    const NshPacket& back = decoded.value();
    CHECK_EQ(back.base.md_type, MdType::FixedLength);
    CHECK_EQ(back.base.ttl, 0x20);
    CHECK_EQ(back.base.length_words, 0x06);
    CHECK_EQ(back.base.next_protocol, NextProtocol::Ipv6);
    CHECK_EQ(back.path.spi, 0xABCDEFu);
    CHECK_EQ(back.path.service_index, 0x10);
    CHECK_EQ(back.fixed_context(0), 0xDEADBEEFu);
    CHECK_EQ(back.fixed_context(1), 0x01020304u);
    CHECK_EQ(back.fixed_context(2), 0xFFFFFFFFu);
    CHECK_EQ(back.fixed_context(3), 0u);
    CHECK(back.payload == packet.payload);

    // Re-encoding must be byte-identical (stable roundtrip).
    auto reencoded = back.encode();
    CHECK(static_cast<bool>(reencoded));
    CHECK(reencoded.value() == wire);
}

NSH_TEST(codec, md2_empty_and_padded_roundtrip) {
    NshPacket packet = NshPacket::make_md2(0x000100, 0x05, NextProtocol::Ipv4, 0x08);

    // Three TLVs exercising 0, 1 (pads 3), 4 (aligned) byte payloads.
    CHECK(static_cast<bool>(
        packet.insert_tlv(0x0001, 0x01, std::vector<uint8_t>{}, false)));
    CHECK(static_cast<bool>(
        packet.insert_tlv(0x0102, 0x03, std::vector<uint8_t>{0x0A, 0x0B}, true)));
    CHECK(static_cast<bool>(
        packet.insert_tlv(0x0304, 0x05, std::vector<uint8_t>{1, 2, 3, 4}, false)));

    std::vector<uint8_t> wire = encode_or_fail(packet);
    // 8-byte base+path + 4 + 8 + 8 = 28 bytes -> 7 words.
    CHECK_EQ(wire.size(), 28u);
    CHECK_EQ(packet.nsh_length_words(), 0x07);
    CHECK_EQ(wire[1] & 0x3Fu, 0x07);

    // First TLV: class 0x0001, type 0x01, C=0, length 0.
    CHECK_EQ(wire[8], 0x00u);
    CHECK_EQ(wire[9], 0x01u);
    CHECK_EQ(wire[10], 0x02u);  // (0x01 << 1) | 0
    CHECK_EQ(wire[11], 0x00u);

    // Second TLV: class 0x0102, type 0x03, critical, 2-byte payload -> pad to 4.
    CHECK_EQ(wire[12], 0x01u);
    CHECK_EQ(wire[13], 0x02u);
    CHECK_EQ(wire[14], 0x07u);  // (0x03 << 1) | C
    CHECK_EQ(wire[15], 0x02u);  // Length in bytes
    CHECK_EQ(wire[16], 0x0Au);
    CHECK_EQ(wire[17], 0x0Bu);
    CHECK_EQ(wire[18], 0x00u);  // pad bytes
    CHECK_EQ(wire[19], 0x00u);

    auto decoded = NshPacket::decode(wire);
    CHECK(static_cast<bool>(decoded));
    const auto& tlvs = decoded.value().variable_contexts();
    CHECK_EQ(tlvs.size(), 3u);
    CHECK_EQ(tlvs[0].metadata_class, 0x0001);
    CHECK_EQ(tlvs[0].type, 0x01);
    CHECK(!tlvs[0].critical);
    CHECK_EQ(tlvs[0].payload.size(), 0u);
    CHECK_EQ(tlvs[1].metadata_class, 0x0102);
    CHECK_EQ(tlvs[1].type, 0x03);
    CHECK(tlvs[1].critical);
    CHECK(tlvs[1].payload == (std::vector<uint8_t>{0x0A, 0x0B}));
    CHECK(tlvs[2].payload == (std::vector<uint8_t>{1, 2, 3, 4}));
    CHECK_EQ(decoded.value().nsh_length_words(), 0x07);
}

NSH_TEST(codec, length_recomputed_on_metadata_edit) {
    NshPacket packet = NshPacket::make_md2(0x10, 0x3);
    auto initial = encode_or_fail(packet);
    CHECK_EQ(initial.size(), 8u);  // Length 2 words with zero TLVs

    CHECK(static_cast<bool>(
        packet.insert_tlv(0x0005, 0x07, std::vector<uint8_t>{0x11, 0x22, 0x33, 0x44, 0x55})));
    // 5 payload bytes pad to 8, plus 4-byte TLV header -> 12 extra bytes.
    CHECK_EQ(packet.nsh_byte_size(), 20u);
    CHECK_EQ(packet.nsh_length_words(), 0x05);

    // Shrink the same TLV to a 1-byte payload: total drops back to 16 bytes.
    CHECK(static_cast<bool>(packet.update_tlv(0x0005, 0x07, std::vector<uint8_t>{0x99}, false)));
    CHECK_EQ(packet.nsh_byte_size(), 16u);
    CHECK_EQ(packet.nsh_length_words(), 0x04);

    // Delete the TLV and Length must return to the 2-word minimum.
    CHECK(packet.delete_tlv(0x0005, 0x07));
    CHECK_EQ(packet.nsh_length_words(), 0x02);
    auto final_wire = encode_or_fail(packet);
    CHECK_EQ(final_wire.size(), 8u);
}

NSH_TEST(codec, reject_malformed_input) {
    NshPacket good = NshPacket::make_md2(0x1, 0x1);
    std::vector<uint8_t> wire = encode_or_fail(good);

    CHECK(!NshPacket::decode(wire.data(), 3));            // truncated base header
    std::vector<uint8_t> bad_length = wire;
    bad_length[1] = (bad_length[1] & 0xC0u) | 0x01u;      // Length claims 1 word
    CHECK(!NshPacket::decode(bad_length));

    std::vector<uint8_t> bad_version = wire;
    bad_version[0] = bad_version[0] | 0xC0u;              // Ver = 3
    CHECK_EQ(NshPacket::decode(bad_version).error(), NshError::UnsupportedVersion);

    // A critical TLV whose declared length runs past the header boundary.
    NshPacket broken = NshPacket::make_md2(0x1, 0x1);
    CHECK(static_cast<bool>(
        broken.insert_tlv(0x0009, 0x02, std::vector<uint8_t>{1, 2, 3}, true)));
    std::vector<uint8_t> broken_wire = encode_or_fail(broken);
    broken_wire[11] = 0x1Fu;  // claim 31 payload bytes though only 4 exist
    CHECK_EQ(NshPacket::decode(broken_wire).error(), NshError::Truncated);
}

NSH_TEST(codec, reject_oversized_tlv_and_header) {
    NshPacket packet = NshPacket::make_md2(0x1, 0x1);
    std::vector<uint8_t> big(32, 0xAB);
    CHECK_EQ(packet.insert_tlv(0x0001, 0x01, std::move(big)).error(),
             NshError::TlvPayloadTooLarge);

    // Fill up to the 63-word ceiling, then one more TLV must overflow Length.
    NshPacket full = NshPacket::make_md2(0x1, 0x1);
    for (int index = 0; index < 15; ++index) {
        CHECK(static_cast<bool>(full.insert_tlv(
            static_cast<uint16_t>(index + 1), 0x10, std::vector<uint8_t>(12, 0))));
    }
    // 8 base/path bytes + 15 * 16-byte TLVs = 248 bytes -> 62 words; a 16th
    // TLV would reach 66 words and cannot fit the 6-bit Length field.
    CHECK_EQ(full.nsh_length_words(), 0x3E);
    CHECK_EQ(full.insert_tlv(0x00FF, 0x20, std::vector<uint8_t>(12, 0)).error(),
             NshError::InvalidLength);
}

NSH_TEST(codec, hand_built_wire_frame_cross_check) {
    // Frame assembled independently of the encoder, following RFC 8300 figures.
    // byte0 = Ver0 | OAM1 | U0 | TTL(0x2A) high nibble = 0x2A
    // byte1 = TTL low2(10b) | Length 4 words       = 0x84
    std::vector<uint8_t> wire = {
        0x2A, 0x84, 0x02, 0x01,
        0x00, 0x01, 0x02, 0x03,  // SPI 0x000102, SI 3
        // TLV: class 0x0ABC, type 0x05, C=1, length 2 + two pad bytes
        0x0A, 0xBC, 0x0B, 0x02, 0x11, 0x22, 0x00, 0x00,
        // payload following the 16-byte (4-word) NSH
        0xDE, 0xAD,
    };

    auto decoded = NshPacket::decode(wire);
    CHECK(static_cast<bool>(decoded));
    const NshPacket& packet = decoded.value();
    CHECK(packet.base.oam);
    CHECK_EQ(packet.base.ttl, 0x2A);
    CHECK_EQ(packet.base.length_words, 0x04);
    CHECK_EQ(packet.base.md_type, MdType::VariableLength);
    CHECK_EQ(packet.path.spi, 0x000102u);
    CHECK_EQ(packet.path.service_index, 0x03);
    CHECK_EQ(packet.variable_contexts().size(), 1u);
    const ContextTlv& tlv = packet.variable_contexts().front();
    CHECK_EQ(tlv.metadata_class, 0x0ABC);
    CHECK_EQ(tlv.type, 0x05);
    CHECK(tlv.critical);
    CHECK(tlv.payload == (std::vector<uint8_t>{0x11, 0x22}));
    CHECK(packet.payload == (std::vector<uint8_t>{0xDE, 0xAD}));

    auto reencoded = packet.encode();
    CHECK(static_cast<bool>(reencoded));
    CHECK(reencoded.value() == wire);  // zero padding reproduces exactly
}
