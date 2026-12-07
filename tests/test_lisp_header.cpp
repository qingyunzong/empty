#include "test_framework.hpp"

#include "lisp/lisp.hpp"

#include <array>
#include <cstring>
#include <string>

using namespace lisp;

namespace {

std::string hex_bytes(const std::array<uint8_t, 8>& bytes) {
    char buffer[32];
    std::snprintf(buffer, sizeof(buffer), "%02x %02x %02x %02x %02x %02x %02x %02x",
                  bytes[0], bytes[1], bytes[2], bytes[3], bytes[4], bytes[5],
                  bytes[6], bytes[7]);
    return buffer;
}

bool bytes_equal(const std::array<uint8_t, 8>& actual,
                const std::array<uint8_t, 8>& expected) {
    return std::memcmp(actual.data(), expected.data(), 8) == 0;
}

void test_flag_bit_positions() {
    LispHeader header;
    header.n = true;
    LISP_CHECK_EQ(header.flags_byte(), kHdrFlagN);
    header = LispHeader{};
    header.l = true;
    LISP_CHECK_EQ(header.flags_byte(), kHdrFlagL);
    header = LispHeader{};
    header.e = true;
    LISP_CHECK_EQ(header.flags_byte(), kHdrFlagE);
    header = LispHeader{};
    header.v = true;
    LISP_CHECK_EQ(header.flags_byte(), kHdrFlagV);
    header = LispHeader{};
    header.i = true;
    LISP_CHECK_EQ(header.flags_byte(), kHdrFlagI);

    uint8_t all_core = kHdrFlagN | kHdrFlagL | kHdrFlagE | kHdrFlagV | kHdrFlagI;
    LISP_CHECK_EQ(all_core, 0xF8u);

    LispHeader decoded = LispHeader::decode(std::array<uint8_t, 8>{0xF8, 0, 0, 0, 0, 0, 0, 0});
    LISP_CHECK(decoded.n && decoded.l && decoded.e && decoded.v && decoded.i);
}

void test_nonce_header_exact_wire_bytes() {
    LispHeader header = make_nonce_header(0x123456u, /*echo=*/true,
                                          0x80000001u, /*with_lsb=*/true);
    // make_nonce_header sets N and E; L is implied by nonzero LSB.
    header.e = false;  // keep the expected byte0 deterministic

    std::array<uint8_t, 8> expected{0xC0, 0x12, 0x34, 0x56, 0x80, 0x00, 0x00, 0x01};
    std::array<uint8_t, 8> actual = header.bytes();
    LISP_CHECK(bytes_equal(actual, expected));
    LISP_CHECK_EQ(hex_bytes(actual), std::string("c0 12 34 56 80 00 00 01"));

    LispHeader decoded = LispHeader::decode(actual);
    LISP_CHECK(decoded.n);
    LISP_CHECK(decoded.l);
    LISP_CHECK(!decoded.e);
    LISP_CHECK(!decoded.v);
    LISP_CHECK_EQ(decoded.nonce, 0x123456u);
    LISP_CHECK_EQ(decoded.locator_status_bits, 0x80000001u);
}

void test_version_header_exact_wire_bytes() {
    LispHeader header = make_version_header(0xABC, 0x005, 0x00000003u, true);
    std::array<uint8_t, 8> expected{0x50, 0xAB, 0xC0, 0x05, 0x00, 0x00, 0x00, 0x03};
    std::array<uint8_t, 8> actual = header.bytes();
    LISP_CHECK(bytes_equal(actual, expected));

    LispHeader decoded = LispHeader::decode(actual);
    LISP_CHECK(decoded.v);
    LISP_CHECK(decoded.l);
    LISP_CHECK(!decoded.n);
    LISP_CHECK_EQ(decoded.source_map_version, static_cast<uint16_t>(0xABC));
    LISP_CHECK_EQ(decoded.dest_map_version, static_cast<uint16_t>(0x005));
    LISP_CHECK_EQ(decoded.locator_status_bits, 3u);
}

void test_all_ones_and_width_masking() {
    std::array<uint8_t, 8> all_ones{0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
    LispHeader decoded = LispHeader::decode(all_ones);
    LISP_CHECK(decoded.n && decoded.l && decoded.e && decoded.v && decoded.i);
    LISP_CHECK_EQ(decoded.low_flags, 0x07u);
    LISP_CHECK_EQ(decoded.source_map_version, static_cast<uint16_t>(4095));
    LISP_CHECK_EQ(decoded.dest_map_version, static_cast<uint16_t>(4095));
    LISP_CHECK_EQ(decoded.locator_status_bits, 0xFFFFFFFFu);

    // Values wider than their fields are masked on encode.
    LispHeader masked;
    masked.n = masked.l = masked.e = masked.i = true;
    masked.low_flags = 0x07;
    masked.v = true;
    masked.source_map_version = 0xFFFF;
    masked.dest_map_version = 0xFFFF;
    masked.nonce = 0xFFFFFFFFu;  // ignored in V mode
    masked.locator_status_bits = 0xFFFFFFFFu;
    std::array<uint8_t, 8> raw = masked.bytes();
    LISP_CHECK(bytes_equal(raw, all_ones));

    LispHeader nonce_masked = make_nonce_header(0x1FFFFFFu, false, 0, false);
    std::array<uint8_t, 8> nonce_raw = nonce_masked.bytes();
    LISP_CHECK_EQ(nonce_raw[1], 0xFFu);
    LISP_CHECK_EQ(nonce_raw[2], 0xFFu);
    LISP_CHECK_EQ(nonce_raw[3], 0xFFu);
    LISP_CHECK_EQ(LispHeader::decode(nonce_raw).nonce, 0xFFFFFFu);
}

void test_header_round_trip_modes() {
    for (uint32_t nonce = 0; nonce < 1000; ++nonce) {
        LispHeader header = make_nonce_header(nonce * 7919u, (nonce & 1) != 0,
                                              nonce * 2654435761u, true);
        LispHeader decoded = LispHeader::decode(header.bytes());
        LISP_CHECK_EQ(decoded.nonce, header.nonce);
        LISP_CHECK_EQ(decoded.locator_status_bits, header.locator_status_bits);
        LISP_CHECK_EQ(decoded.e, header.e);
        LISP_CHECK(decoded.n && decoded.l && !decoded.v);
    }

    for (uint16_t src = 0; src < 4096; src += 137) {
        for (uint16_t dst = 0; dst < 4096; dst += 251) {
            LispHeader header = make_version_header(src, dst, 0xDEADBEEFu, true);
            LispHeader decoded = LispHeader::decode(header.bytes());
            LISP_CHECK_EQ(decoded.source_map_version, src);
            LISP_CHECK_EQ(decoded.dest_map_version, dst);
            LISP_CHECK_EQ(decoded.locator_status_bits, 0xDEADBEEFu);
            LISP_CHECK(decoded.v && decoded.l);
        }
    }
}

void test_status_bit_ordinal_mapping() {
    LispHeader header;
    header.set_status_bit(0, true);
    header.set_status_bit(31, true);
    header.set_status_bit(7, true);
    LISP_CHECK_EQ(header.locator_status_bits, (1u << 0) | (1u << 7) | (1u << 31));
    LISP_CHECK(header.l);
    header.set_status_bit(7, false);
    LISP_CHECK(!header.status_bit(7));
    LISP_CHECK(header.status_bit(0) && header.status_bit(31));

    // Encoded word is big-endian and decodes back to the same 32-bit value.
    LispHeader decoded = LispHeader::decode(header.bytes());
    LISP_CHECK_EQ(decoded.locator_status_bits, header.locator_status_bits);
}

}  // namespace

void run_lisp_header_tests() {
    RUN_TEST(test_flag_bit_positions);
    RUN_TEST(test_nonce_header_exact_wire_bytes);
    RUN_TEST(test_version_header_exact_wire_bytes);
    RUN_TEST(test_all_ones_and_width_masking);
    RUN_TEST(test_header_round_trip_modes);
    RUN_TEST(test_status_bit_ordinal_mapping);
}
