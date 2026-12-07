#include "erps/codec.hpp"

#include <algorithm>

namespace erps {
namespace {

inline std::uint16_t readBe16(const std::uint8_t* data) noexcept {
    return static_cast<std::uint16_t>(
        (static_cast<std::uint16_t>(data[0]) << 8) |
        static_cast<std::uint16_t>(data[1]));
}

inline void writeBe16(std::uint8_t* data, std::uint16_t value) noexcept {
    data[0] = static_cast<std::uint8_t>((value >> 8) & 0xFFu);
    data[1] = static_cast<std::uint8_t>(value & 0xFFu);
}

inline bool isKnownRequest(std::uint8_t request) noexcept {
    switch (request) {
        case static_cast<std::uint8_t>(Request::Nr):
        case static_cast<std::uint8_t>(Request::Sf):
        case static_cast<std::uint8_t>(Request::Fs):
        case static_cast<std::uint8_t>(Request::Ms):
        case static_cast<std::uint8_t>(Request::Event):
            return true;
        default:
            return false;
    }
}

inline bool isZero(const std::uint8_t* data, std::size_t length) noexcept {
    for (std::size_t i = 0; i < length; ++i) {
        if (data[i] != 0) {
            return false;
        }
    }
    return true;
}

}  // namespace

const char* toString(DecodeError error) noexcept {
    switch (error) {
        case DecodeError::None: return "none";
        case DecodeError::TooShort: return "frame too short";
        case DecodeError::TooLong: return "frame too long";
        case DecodeError::BadEtherType: return "unexpected EtherType";
        case DecodeError::BadDestination: return "unexpected R-APS destination";
        case DecodeError::BadSource: return "zero source MAC";
        case DecodeError::BadVersion: return "unsupported ERPS version";
        case DecodeError::BadOpCode: return "unexpected R-APS OpCode";
        case DecodeError::BadTlvOffset: return "unexpected R-APS TLV offset";
        case DecodeError::BadFlags: return "non-zero R-APS Flags";
        case DecodeError::InvalidRequest: return "unknown Request/State code";
        case DecodeError::BadSubCode: return "non-zero sub-code on non-Event PDU";
        case DecodeError::BadStatusReserved: return "non-zero reserved status bits";
        case DecodeError::BadReserved2: return "non-zero Reserved 2";
    }
    return "unknown decode error";
}

std::array<std::uint8_t, kRapsFrameSize> Codec::encode(const RapsPdu& pdu) const noexcept {
    return encode(pdu, pdu.node_id);
}

std::array<std::uint8_t, kRapsFrameSize> Codec::encode(
    const RapsPdu& pdu, const MacAddress& source) const noexcept {
    std::array<std::uint8_t, kRapsFrameSize> frame{};

    std::copy(kRapsDestinationPrefix.begin(), kRapsDestinationPrefix.end(), frame.begin());
    frame[5] = options_.ring_id;

    std::copy(source.begin(), source.end(), frame.begin() + 6);

    writeBe16(frame.data() + 12, kRapsEtherType);

    frame[14] = static_cast<std::uint8_t>(
        ((pdu.mel & 0x07u) << 5) | (pdu.version & 0x1Fu));
    frame[15] = kRapsOpCode;
    frame[16] = pdu.flags;
    frame[17] = kRapsTlvOffset;

    const std::uint8_t request =
        static_cast<std::uint8_t>(pdu.request) & 0x0Fu;
    frame[18] = static_cast<std::uint8_t>((request << 4) | (pdu.sub_code & 0x0Fu));

    std::uint8_t status = 0;
    if (pdu.rb) {
        status |= kRapsStatusRb;
    }
    if (pdu.dnf) {
        status |= kRapsStatusDnf;
    }
    if (pdu.version >= kRapsVersionV2 && pdu.bpr) {
        status |= kRapsStatusBprV2;
    }
    frame[19] = status;

    std::copy(pdu.node_id.begin(), pdu.node_id.end(), frame.begin() + 20);
    std::copy(pdu.reserved2.begin(), pdu.reserved2.end(), frame.begin() + 26);

    return frame;
}

DecodeResult Codec::decode(
    const std::array<std::uint8_t, kRapsFrameSize>& frame) const noexcept {
    return decode(frame.data(), frame.size());
}

DecodeResult Codec::decode(
    const std::uint8_t* data, std::size_t length) const noexcept {
    DecodeResult result{};

    if (data == nullptr || length < kRapsFrameSize) {
        result.error = DecodeError::TooShort;
        return result;
    }
    if (length > kMaxEthernetFrameSize) {
        result.error = DecodeError::TooLong;
        return result;
    }

    if (!std::equal(kRapsDestinationPrefix.begin(), kRapsDestinationPrefix.end() - 1, data) ||
        data[5] != options_.ring_id) {
        result.error = DecodeError::BadDestination;
        return result;
    }

    if (readBe16(data + 12) != kRapsEtherType) {
        result.error = DecodeError::BadEtherType;
        return result;
    }

    if (isZero(data + 6, 6)) {
        result.error = DecodeError::BadSource;
        return result;
    }

    const std::uint8_t version = data[14] & 0x1Fu;
    if (version > kRapsVersionV2 ||
        (options_.require_v2 && version != kRapsVersionV2)) {
        result.error = DecodeError::BadVersion;
        return result;
    }

    if (data[15] != kRapsOpCode) {
        result.error = DecodeError::BadOpCode;
        return result;
    }
    if (options_.reject_nonzero_flags && data[16] != 0) {
        result.error = DecodeError::BadFlags;
        return result;
    }
    if (data[17] != kRapsTlvOffset) {
        result.error = DecodeError::BadTlvOffset;
        return result;
    }

    const std::uint8_t request_nibble = static_cast<std::uint8_t>(data[18] >> 4);
    if (!isKnownRequest(request_nibble)) {
        result.error = DecodeError::InvalidRequest;
        return result;
    }

    const std::uint8_t sub_code = static_cast<std::uint8_t>(data[18] & 0x0Fu);
    if (request_nibble != static_cast<std::uint8_t>(Request::Event) && sub_code != 0) {
        result.error = DecodeError::BadSubCode;
        return result;
    }

    const std::uint8_t status = data[19];
    if (options_.reject_nonzero_reserved) {
        const std::uint8_t reserved_mask =
            version == kRapsVersionV1 ? kRapsStatusReservedV1 : kRapsStatusReservedV2;
        if ((status & reserved_mask) != 0) {
            result.error = DecodeError::BadStatusReserved;
            return result;
        }
    }
    if (options_.reject_nonzero_reserved && !isZero(data + 26, 24)) {
        result.error = DecodeError::BadReserved2;
        return result;
    }

    RapsFrame decoded{};
    std::copy(data, data + 6, decoded.destination.begin());
    std::copy(data + 6, data + 12, decoded.source.begin());

    decoded.pdu.mel = static_cast<std::uint8_t>(data[14] >> 5);
    decoded.pdu.version = version;
    decoded.pdu.request = static_cast<Request>(request_nibble);
    decoded.pdu.sub_code = sub_code;
    decoded.pdu.rb = (status & kRapsStatusRb) != 0;
    decoded.pdu.dnf = (status & kRapsStatusDnf) != 0;
    decoded.pdu.bpr =
        version >= kRapsVersionV2 && (status & kRapsStatusBprV2) != 0;
    decoded.pdu.flags = data[16];
    std::copy(data + 20, data + 26, decoded.pdu.node_id.begin());
    std::copy(data + 26, data + 50, decoded.pdu.reserved2.begin());

    result.ok = true;
    result.error = DecodeError::None;
    result.frame = decoded;
    return result;
}

}  // namespace erps
