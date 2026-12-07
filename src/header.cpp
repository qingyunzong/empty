#include "trill/header.hpp"

#include <cstring>

namespace trill {

namespace {

constexpr std::uint8_t kVersionShift = 6;
constexpr std::uint8_t kMulticastBit = 0x20;
constexpr std::uint8_t kOpLengthMask = 0x0F;
constexpr std::uint8_t kHopCountMask = 0x3F;
constexpr std::uint8_t kMaxOpLength = 0x0F;

}  // namespace

const char* toString(HeaderError error) noexcept {
    switch (error) {
        case HeaderError::kNone:
            return "none";
        case HeaderError::kBufferTooSmall:
            return "buffer too small";
        case HeaderError::kBadVersion:
            return "unsupported TRILL version";
        case HeaderError::kBadOpLength:
            return "invalid options length";
        case HeaderError::kHopCountZero:
            return "hop count is zero";
        case HeaderError::kReservedEgressNickname:
            return "egress nickname is reserved";
        case HeaderError::kReservedIngressNickname:
            return "ingress nickname is reserved";
    }
    return "unknown header error";
}

HeaderError encodeHeader(const TrillHeader& header, std::uint8_t* out,
                         std::size_t outSize) noexcept {
    if (out == nullptr || outSize < kTrillHeaderSize) {
        return HeaderError::kBufferTooSmall;
    }
    if (header.version != kTrillVersion) {
        return HeaderError::kBadVersion;
    }
    if (header.opLength > kMaxOpLength) {
        return HeaderError::kBadOpLength;
    }
    if (header.hopCount == 0 || header.hopCount > kMaxHopCount) {
        return HeaderError::kHopCountZero;
    }
    if (isReservedNickname(header.egressNickname)) {
        return HeaderError::kReservedEgressNickname;
    }
    if (isReservedNickname(header.ingressNickname)) {
        return HeaderError::kReservedIngressNickname;
    }

    std::uint8_t first = static_cast<std::uint8_t>(
        (header.version << kVersionShift) |
        (header.reserved != 0 ? 0x10 : 0x00) |
        (header.multicast ? kMulticastBit : 0x00) |
        (header.opLength & kOpLengthMask));

    out[0] = first;
    out[1] = header.hopCount & kHopCountMask;
    out[2] = static_cast<std::uint8_t>(header.egressNickname >> 8);
    out[3] = static_cast<std::uint8_t>(header.egressNickname & 0xFF);
    out[4] = static_cast<std::uint8_t>(header.ingressNickname >> 8);
    out[5] = static_cast<std::uint8_t>(header.ingressNickname & 0xFF);
    return HeaderError::kNone;
}

std::vector<std::uint8_t> encodeHeader(const TrillHeader& header) {
    std::vector<std::uint8_t> buffer(kTrillHeaderSize, 0);
    HeaderError error = encodeHeader(header, buffer.data(), buffer.size());
    if (error != HeaderError::kNone) {
        return {};
    }
    return buffer;
}

HeaderError decodeHeader(const std::uint8_t* data, std::size_t size,
                         TrillHeader& header) noexcept {
    if (data == nullptr || size < kTrillHeaderSize) {
        return HeaderError::kBufferTooSmall;
    }

    const std::uint8_t first = data[0];
    const std::uint8_t version = static_cast<std::uint8_t>(first >> kVersionShift);
    if (version != kTrillVersion) {
        return HeaderError::kBadVersion;
    }

    const std::uint8_t hopCount = data[1] & kHopCountMask;
    if (hopCount == 0) {
        return HeaderError::kHopCountZero;
    }

    Nickname egress = static_cast<Nickname>((static_cast<std::uint16_t>(data[2]) << 8) |
                                            data[3]);
    Nickname ingress = static_cast<Nickname>((static_cast<std::uint16_t>(data[4]) << 8) |
                                             data[5]);
    if (isReservedNickname(egress)) {
        return HeaderError::kReservedEgressNickname;
    }
    if (isReservedNickname(ingress)) {
        return HeaderError::kReservedIngressNickname;
    }

    header.version = version;
    header.reserved = (first & 0x10) ? 1 : 0;
    header.multicast = (first & kMulticastBit) != 0;
    header.opLength = first & kOpLengthMask;
    header.hopCount = hopCount;
    header.egressNickname = egress;
    header.ingressNickname = ingress;
    return HeaderError::kNone;
}

HeaderError decodeHeader(const std::vector<std::uint8_t>& data,
                         TrillHeader& header) noexcept {
    return decodeHeader(data.data(), data.size(), header);
}

HeaderError decrementHopCount(std::uint8_t* frame, std::size_t size) noexcept {
    if (frame == nullptr || size < kTrillHeaderSize) {
        return HeaderError::kBufferTooSmall;
    }
    const std::uint8_t current = frame[1] & kHopCountMask;
    if (current == 0) {
        return HeaderError::kHopCountZero;
    }
    const std::uint8_t next = static_cast<std::uint8_t>(current - 1);
    frame[1] = static_cast<std::uint8_t>((frame[1] & ~kHopCountMask) | next);
    return next == 0 ? HeaderError::kHopCountZero : HeaderError::kNone;
}

}  // namespace trill
