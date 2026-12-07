#include "mplstp/psc.hpp"

#include <cstring>

namespace mplstp {

namespace {

constexpr bool isKnownRequest(std::uint8_t code) {
    // RF (2) is defined but must never be generated in bidirectional 1:1;
    // the decoder still accepts it because RFC 6378 assigns the code point.
    return code <= static_cast<std::uint8_t>(Request::Lockout);
}

constexpr bool isKnownPath(std::uint8_t code) {
    return code <= static_cast<std::uint8_t>(Path::Protection);
}

} // namespace

PscStatus encodePsc(const PscHeader& header, std::uint8_t* out,
                    std::uint16_t outCapacity) {
    if (out == nullptr) {
        return PscStatus::NullBuffer;
    }
    if (outCapacity < kPscHeaderSize) {
        return PscStatus::BufferTooShort;
    }
    if (header.version != kPscVersion) {
        return PscStatus::BadVersion;
    }
    const auto requestCode = static_cast<std::uint8_t>(header.request);
    if (!isKnownRequest(requestCode)) {
        return PscStatus::UnknownRequest;
    }
    const auto ptCode = static_cast<std::uint8_t>(header.protectionType);
    if (ptCode > static_cast<std::uint8_t>(ProtectionType::Switched1to1)) {
        return PscStatus::BadProtectionType;
    }
    const auto pathCode = static_cast<std::uint8_t>(header.path);
    if (!isKnownPath(pathCode)) {
        return PscStatus::BadPath;
    }
    if (header.tlvLength > kMaxTlvLen) {
        return PscStatus::TlvLenOutOfRange;
    }

    // RFC 6378 Appendix A.2: 3-bit Version (high nibble, low bit reserved 0)
    // followed by the 5-bit Request code.
    const std::uint8_t byte0 =
        static_cast<std::uint8_t>(((header.version & 0x07U) << 5) |
                                  (requestCode & 0x1FU));
    const std::uint8_t byte1 = static_cast<std::uint8_t>(
        (ptCode << 6) | (header.revertive ? 0x20U : 0x00U) |
        (header.fPath ? 0x10U : 0x00U) | (pathCode & 0x0FU));

    out[0] = byte0;
    out[1] = byte1;
    out[2] = static_cast<std::uint8_t>(header.tlvLength >> 8);
    out[3] = static_cast<std::uint8_t>(header.tlvLength & 0xFFU);
    return PscStatus::Ok;
}

PscStatus decodePsc(const std::uint8_t* in, std::uint16_t inLength,
                    PscHeader& header) {
    if (in == nullptr) {
        return PscStatus::NullBuffer;
    }
    if (inLength < kPscHeaderSize) {
        return PscStatus::BufferTooShort;
    }

    const std::uint8_t version = static_cast<std::uint8_t>((in[0] >> 5) & 0x07U);
    if (version != kPscVersion) {
        return PscStatus::BadVersion;
    }
    const std::uint8_t requestCode = static_cast<std::uint8_t>(in[0] & 0x1FU);
    if (requestCode > static_cast<std::uint8_t>(Request::Lockout)) {
        return PscStatus::UnknownRequest;
    }
    const std::uint8_t ptCode = static_cast<std::uint8_t>(in[1] >> 6);
    if (ptCode > static_cast<std::uint8_t>(ProtectionType::Switched1to1)) {
        return PscStatus::BadProtectionType;
    }
    const std::uint8_t pathCode = static_cast<std::uint8_t>(in[1] & 0x0FU);
    if (!isKnownPath(pathCode)) {
        return PscStatus::BadPath;
    }

    const std::uint16_t tlvLength =
        static_cast<std::uint16_t>((static_cast<std::uint16_t>(in[2]) << 8) |
                                   in[3]);
    if (tlvLength > kMaxTlvLen) {
        return PscStatus::TlvLenOutOfRange;
    }
    // The declared TLV block must actually fit in the received datagram.
    if (static_cast<std::uint32_t>(kPscHeaderSize) + tlvLength > inLength) {
        return PscStatus::TlvLenOutOfRange;
    }

    header.version = version;
    header.request = static_cast<Request>(requestCode);
    header.protectionType = static_cast<ProtectionType>(ptCode);
    header.revertive = (in[1] & 0x20U) != 0;
    header.fPath = (in[1] & 0x10U) != 0;
    header.path = static_cast<Path>(pathCode);
    header.tlvLength = tlvLength;
    return PscStatus::Ok;
}

unsigned int requestPriority(Request request) {
    switch (request) {
    case Request::Lockout:
        return 9;
    case Request::SignalFailProtection:
        return 8;
    case Request::ForcedSwitch:
        return 7;
    case Request::SignalFailWorking:
        return 6;
    case Request::ManualSwitch:
        return 5;
    case Request::WaitToRestore:
        return 4;
    case Request::Exercise:
        return 3;
    case Request::DoNotRevert:
        return 2;
    case Request::ReverseRequest:
        return 1;
    case Request::NoRequest:
        return 0;
    }
    return 0;
}

const char* toString(Request request) {
    switch (request) {
    case Request::NoRequest: return "NR";
    case Request::DoNotRevert: return "DNR";
    case Request::ReverseRequest: return "RF";
    case Request::WaitToRestore: return "WTR";
    case Request::Exercise: return "EXER";
    case Request::ManualSwitch: return "MS";
    case Request::SignalFailWorking: return "SF-W";
    case Request::ForcedSwitch: return "FS";
    case Request::SignalFailProtection: return "SF-P";
    case Request::Lockout: return "LO";
    }
    return "?";
}

const char* toString(PscState state) {
    switch (state) {
    case PscState::Normal: return "Normal";
    case PscState::Unavailable: return "Unavailable";
    case PscState::ProtectingAdministrative: return "ProtectingAdministrative";
    case PscState::ProtectingFailure: return "ProtectingFailure";
    case PscState::WaitToRestore: return "WaitToRestore";
    case PscState::DoNotRevert: return "DoNotRevert";
    }
    return "?";
}

const char* toString(LocalEvent event) {
    switch (event) {
    case LocalEvent::Lockout: return "LO";
    case LocalEvent::SignalFailProtection: return "SF-P";
    case LocalEvent::ForcedSwitch: return "FS";
    case LocalEvent::SignalFailWorking: return "SF-W";
    case LocalEvent::ManualSwitch: return "MS";
    case LocalEvent::Exercise: return "EXER";
    case LocalEvent::Clear: return "Clear";
    case LocalEvent::WtrExpires: return "WTR-Expires";
    }
    return "?";
}

const char* toString(PscStatus status) {
    switch (status) {
    case PscStatus::Ok: return "Ok";
    case PscStatus::NullBuffer: return "NullBuffer";
    case PscStatus::BufferTooShort: return "BufferTooShort";
    case PscStatus::BadVersion: return "BadVersion";
    case PscStatus::UnknownRequest: return "UnknownRequest";
    case PscStatus::BadProtectionType: return "BadProtectionType";
    case PscStatus::BadPath: return "BadPath";
    case PscStatus::TlvLenOutOfRange: return "TlvLenOutOfRange";
    }
    return "?";
}

} // namespace mplstp
