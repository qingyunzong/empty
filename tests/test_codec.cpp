#include "erps/codec.hpp"

#include "test_framework.hpp"

#include <array>
#include <cstdint>

namespace {

using namespace erps;

constexpr MacAddress kSrc = {0x02, 0x11, 0x22, 0x33, 0x44, 0x55};

RapsPdu makePdu(Request request) {
    RapsPdu pdu{};
    pdu.mel = 0;
    pdu.version = kRapsVersionV2;
    pdu.request = request;
    pdu.rb = true;
    pdu.dnf = true;
    pdu.bpr = true;
    pdu.node_id = kSrc;
    pdu.reserved2.fill(0x5A);
    return pdu;
}

}  // namespace

TEST_CASE(codec_roundtrip_all_request_codes) {
    const Codec codec;
    const std::array<Request, 4> requests = {
        Request::Nr, Request::Sf, Request::Fs, Request::Ms};

    for (Request request : requests) {
        RapsPdu pdu = makePdu(request);
        pdu.rb = request == Request::Nr;
        pdu.dnf = request == Request::Sf;
        pdu.bpr = request == Request::Fs;
        const auto wire = codec.encode(pdu);
        const DecodeResult decoded = codec.decode(wire);
        CHECK(decoded.ok);
        CHECK_EQ(decoded.error, DecodeError::None);
        CHECK_EQ(decoded.frame.pdu.request, request);
        CHECK_EQ(decoded.frame.pdu.rb, pdu.rb);
        CHECK_EQ(decoded.frame.pdu.dnf, pdu.dnf);
        CHECK_EQ(decoded.frame.pdu.bpr, pdu.bpr);
        CHECK_EQ(decoded.frame.pdu.version, kRapsVersionV2);
        CHECK_EQ(decoded.frame.pdu.node_id, kSrc);
        CHECK_EQ(decoded.frame.destination[5], 0x01);
    }
}

TEST_CASE(codec_wire_layout_is_big_endian_and_standard) {
    const Codec codec;
    RapsPdu pdu = makePdu(Request::Sf);
    pdu.rb = true;
    pdu.dnf = false;
    pdu.bpr = true;
    const auto wire = codec.encode(pdu);

    const std::array<std::uint8_t, 6> expected_dst = {
        0x01, 0x19, 0xA7, 0x00, 0x00, 0x01};
    for (std::size_t i = 0; i < expected_dst.size(); ++i) {
        CHECK_EQ(wire[i], expected_dst[i]);
    }
    CHECK_EQ(wire[12], 0x89);
    CHECK_EQ(wire[13], 0x02);
    CHECK_EQ(wire[14], 0x01);  // MEL 0, version 1 (v2)
    CHECK_EQ(wire[15], 0x28);
    CHECK_EQ(wire[16], 0x00);
    CHECK_EQ(wire[17], 0x20);
    CHECK_EQ(wire[18] >> 4, 0x0B);
    CHECK_EQ(wire[18] & 0x0F, 0x00);
    CHECK_EQ(wire[19], 0xA0);  // RB + BPR
    for (std::size_t i = 0; i < 6; ++i) {
        CHECK_EQ(wire[20 + i], kSrc[i]);
    }
    CHECK_EQ(wire.size(), 50u);
}

TEST_CASE(codec_event_subcode_and_reserved_roundtrip) {
    const Codec codec;
    RapsPdu pdu = makePdu(Request::Event);
    pdu.sub_code = 0x5;
    pdu.rb = false;
    pdu.dnf = false;
    pdu.bpr = false;
    const auto wire = codec.encode(pdu);
    const DecodeResult decoded = codec.decode(wire);
    CHECK(decoded.ok);
    CHECK_EQ(decoded.frame.pdu.request, Request::Event);
    CHECK_EQ(decoded.frame.pdu.sub_code, 0x5);
}

TEST_CASE(codec_accepts_ethernet_padding) {
    const Codec codec;
    RapsPdu pdu = makePdu(Request::Nr);
    const auto wire = codec.encode(pdu);
    std::array<std::uint8_t, 64> padded{};
    for (std::size_t i = 0; i < wire.size(); ++i) {
        padded[i] = wire[i];
    }
    const DecodeResult decoded = codec.decode(padded.data(), padded.size());
    CHECK(decoded.ok);
    CHECK_EQ(decoded.frame.pdu.request, Request::Nr);
}

TEST_CASE(codec_rejects_malformed_frames) {
    const Codec codec;
    RapsPdu pdu = makePdu(Request::Nr);
    pdu.rb = false;
    pdu.dnf = false;
    pdu.bpr = false;
    const auto good = codec.encode(pdu);

    CHECK(!codec.decode(nullptr, 0).ok);
    CHECK_EQ(codec.decode(nullptr, 0).error, DecodeError::TooShort);
    CHECK(!codec.decode(good.data(), 0).ok);
    CHECK(!codec.decode(good.data(), good.size() - 1).ok);

    {
        auto bad = good;
        bad[12] = 0x88;
        bad[13] = 0x09;
        CHECK_EQ(codec.decode(bad).error, DecodeError::BadEtherType);
    }
    {
        auto bad = good;
        bad[15] = 0x29;
        CHECK_EQ(codec.decode(bad).error, DecodeError::BadOpCode);
    }
    {
        auto bad = good;
        bad[17] = 0x21;
        CHECK_EQ(codec.decode(bad).error, DecodeError::BadTlvOffset);
    }
    {
        auto bad = good;
        bad[18] = 0x50;  // request 0x5 is not defined
        CHECK_EQ(codec.decode(bad).error, DecodeError::InvalidRequest);
    }
    {
        auto bad = good;
        bad[18] = 0x01;  // non-zero sub-code for NR
        CHECK_EQ(codec.decode(bad).error, DecodeError::BadSubCode);
    }
    {
        auto bad = good;
        bad[14] = 0x02;  // version 2 is undefined
        CHECK_EQ(codec.decode(bad).error, DecodeError::BadVersion);
    }
    {
        auto bad = good;
        bad[6] = bad[7] = bad[8] = bad[9] = bad[10] = bad[11] = 0;
        CHECK_EQ(codec.decode(bad).error, DecodeError::BadSource);
    }
    {
        auto bad = good;
        bad[0] = 0x00;
        CHECK_EQ(codec.decode(bad).error, DecodeError::BadDestination);
    }
}

TEST_CASE(codec_every_truncation_is_rejected_without_crash) {
    const Codec codec;
    RapsPdu pdu = makePdu(Request::Sf);
    const auto good = codec.encode(pdu);
    for (std::size_t length = 0; length < good.size(); ++length) {
        const DecodeResult result = codec.decode(good.data(), length);
        CHECK(!result.ok);
    }
}

TEST_CASE(codec_strict_reserved_and_flags_modes) {
    Codec::Options options{};
    options.reject_nonzero_flags = true;
    options.reject_nonzero_reserved = true;
    const Codec strict(options);

    RapsPdu pdu = makePdu(Request::Nr);
    pdu.rb = false;
    pdu.dnf = false;
    pdu.bpr = false;
    pdu.reserved2.fill(0);
    pdu.flags = 0;
    auto wire = strict.encode(pdu);
    CHECK(strict.decode(wire).ok);

    wire[16] = 0x01;
    CHECK_EQ(strict.decode(wire).error, DecodeError::BadFlags);

    wire = strict.encode(pdu);
    wire[19] |= 0x01;
    CHECK_EQ(strict.decode(wire).error, DecodeError::BadStatusReserved);

    wire = strict.encode(pdu);
    wire[26] = 0x01;
    CHECK_EQ(strict.decode(wire).error, DecodeError::BadReserved2);
}

TEST_CASE(codec_v1_roundtrip_when_v2_not_required) {
    Codec::Options options{};
    options.require_v2 = false;
    const Codec codec(options);
    RapsPdu pdu = makePdu(Request::Nr);
    pdu.version = kRapsVersionV1;
    pdu.bpr = false;
    pdu.rb = true;
    const auto wire = codec.encode(pdu);
    const DecodeResult decoded = codec.decode(wire);
    CHECK(decoded.ok);
    CHECK_EQ(decoded.frame.pdu.version, kRapsVersionV1);
    CHECK_EQ(decoded.frame.pdu.rb, true);
}
