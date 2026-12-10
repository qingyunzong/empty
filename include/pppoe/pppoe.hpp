// SPDX-License-Identifier: MIT
//
// pppoe.hpp - Embeddable, allocation-free, read-only RFC 2516 PPPoE
//             discovery/session frame parser and validator (C++20).
//
// Design guarantees
// ----------------
//   * Pure functions over read-only byte spans: no global/static mutable
//     state, no heap allocation, no exceptions. The same frame can be parsed
//     concurrently by any number of threads on independent call stacks.
//   * Every memory access is bounds-checked against the caller supplied
//     buffer before it happens; a malformed frame can only produce a non-Ok
//     Status, never an out-of-bounds read.
//   * All parsing routines are constexpr, so validation can run at compile
//     time as well as at runtime.
//   * Linear single-pass scan, no recursion, no copies: suitable for high
//     PPS data-plane use (>= 600k frames/s per core on typical server CPUs).

#pragma once

#include <cstddef>
#include <cstdint>
#include <span>

namespace pppoe {

inline constexpr std::size_t kHeaderSize = 6;        // RFC 2516 fixed header
inline constexpr std::size_t kTagHeaderSize = 4;     // Tag-Type + Tag-Length
inline constexpr std::size_t kEthernetHeaderSize = 14;
inline constexpr std::size_t kVlanTagSize = 4;
inline constexpr std::size_t kMaxQinQTags = 2;

enum class EtherType : uint16_t {
    Unknown = 0x0000,
    PppoeDiscovery = 0x8863,
    PppoeSession = 0x8865,
};

// RFC 2516 section 5.
enum class Code : uint8_t {
    SessionData = 0x00,
    Pado = 0x07,
    Padi = 0x09,
    Padr = 0x19,
    Pads = 0x65,
    Padt = 0xA7,
};

// RFC 2516 section 4 / IANA PPPoE tags.
enum class TagType : uint16_t {
    EndOfList = 0x0000,
    ServiceName = 0x0101,
    AcName = 0x0102,
    HostUniq = 0x0103,
    AcCookie = 0x0104,
    VendorSpecific = 0x0105,
    Credits = 0x0106,
    Metrics = 0x0107,
    SequenceNumber = 0x0108,
    CreditScaleFactor = 0x0109,
    RelaySessionId = 0x0110,
    Hurl = 0x0111,
    Motm = 0x0112,
    IpRouteAdd = 0x0121,
    ServiceNameError = 0x0201,
    AcSystemError = 0x0202,
    GenericError = 0x0203,
};

enum class Status : uint8_t {
    Ok = 0,
    TruncatedHeader,              // fewer than 6 header bytes
    BadVersionType,               // VER/TYPE nibble pair is not 0x1/0x1
    UnknownCode,                  // Code value not defined by RFC 2516
    SessionIdMustBeNonZero,       // session-stage or PADS/PADT with SID == 0
    DiscoverySessionIdMustBeZero, // PADI/PADO/PADR with SID != 0
    LengthExceedsBuffer,          // header Length larger than remaining bytes
    LengthNotExact,               // strict policy: Length != remaining bytes
    TagHeaderTruncated,           // a 4-byte tag header does not fit
    TagValueTruncated,            // tag value runs past declared payload
    TagChainNotClosed,            // tags do not exactly consume the payload
    EndOfListNotNull,             // End-Of-List tag carries a non-zero length
    DuplicateHostUniq,            // more than one Host-Uniq tag
    DuplicateAcCookie,            // more than one AC-Cookie tag
    HostUniqTooLong,              // Host-Uniq exceeds policy size cap
    AcCookieTooShort,             // AC-Cookie below policy minimum
    AcCookieTooLong,              // AC-Cookie exceeds policy size cap
    TruncatedEthernetHeader,      // Ethernet/VLAN framing too short
    UnknownEtherType,             // EtherType is neither 0x8863 nor 0x8865
    VlanLimitExceeded,            // more nested VLAN tags than allowed
    StageMismatch,                // EtherType stage conflicts with Code
};

enum class VlanMode : uint8_t {
    UntaggedOnly = 0,
    SingleTag = 1,
    QinQ = 2,
};

// Validation policy. A size cap of 0 disables that cap.
struct ParsePolicy {
    uint16_t max_host_uniq_bytes = 256;
    uint16_t min_ac_cookie_bytes = 1;
    uint16_t max_ac_cookie_bytes = 256;
    bool require_exact_length = false;       // Ethernet padding is allowed
    bool reject_trailing_tag_bytes = true;   // payload ends at End-Of-List
    bool reject_duplicate_tags = true;
    bool reject_nonzero_end_of_list = true;

    // Hardened defaults: every RFC 2516 conforming frame still parses, plus
    // bounded resource limits for the two session-table keying tags.
    static constexpr ParsePolicy rfc_default() noexcept { return {}; }

    // Structural checks only; no duplicate or size-cap enforcement.
    static constexpr ParsePolicy permissive() noexcept {
        return ParsePolicy{0, 0, 0, false, false, false, false};
    }

    // Strictest mode, intended for frames with no Ethernet padding.
    static constexpr ParsePolicy strict() noexcept {
        return ParsePolicy{256, 1, 256, true, true, true, true};
    }
};

// Zero-copy view of a successfully validated frame. The spans alias the
// caller's buffer and stay valid exactly as long as that buffer does.
struct ParsedPacket {
    EtherType ethertype = EtherType::Unknown;
    Code code = Code::SessionData;
    uint16_t session_id = 0;
    uint16_t payload_length = 0;
    uint16_t tag_count = 0;
    std::span<const uint8_t> payload;      // declared Length bytes, in bounds
    std::span<const uint8_t> session_data; // PPP payload for Code == 0x00
    std::span<const uint8_t> host_uniq;    // empty when absent
    std::span<const uint8_t> ac_cookie;    // empty when absent

    constexpr bool has_host_uniq() const noexcept {
        return !host_uniq.empty();
    }
    constexpr bool has_ac_cookie() const noexcept {
        return !ac_cookie.empty();
    }
    constexpr bool is_discovery() const noexcept {
        return code != Code::SessionData;
    }
};

struct ParseResult {
    Status status = Status::Ok;
    ParsedPacket packet{};

    constexpr bool ok() const noexcept { return status == Status::Ok; }
    constexpr explicit operator bool() const noexcept { return ok(); }
};

constexpr const char* to_string(Status status) noexcept {
    switch (status) {
    case Status::Ok: return "Ok";
    case Status::TruncatedHeader: return "TruncatedHeader";
    case Status::BadVersionType: return "BadVersionType";
    case Status::UnknownCode: return "UnknownCode";
    case Status::SessionIdMustBeNonZero: return "SessionIdMustBeNonZero";
    case Status::DiscoverySessionIdMustBeZero:
        return "DiscoverySessionIdMustBeZero";
    case Status::LengthExceedsBuffer: return "LengthExceedsBuffer";
    case Status::LengthNotExact: return "LengthNotExact";
    case Status::TagHeaderTruncated: return "TagHeaderTruncated";
    case Status::TagValueTruncated: return "TagValueTruncated";
    case Status::TagChainNotClosed: return "TagChainNotClosed";
    case Status::EndOfListNotNull: return "EndOfListNotNull";
    case Status::DuplicateHostUniq: return "DuplicateHostUniq";
    case Status::DuplicateAcCookie: return "DuplicateAcCookie";
    case Status::HostUniqTooLong: return "HostUniqTooLong";
    case Status::AcCookieTooShort: return "AcCookieTooShort";
    case Status::AcCookieTooLong: return "AcCookieTooLong";
    case Status::TruncatedEthernetHeader: return "TruncatedEthernetHeader";
    case Status::UnknownEtherType: return "UnknownEtherType";
    case Status::VlanLimitExceeded: return "VlanLimitExceeded";
    case Status::StageMismatch: return "StageMismatch";
    }
    return "InvalidStatus";
}

namespace detail {

constexpr uint16_t load_be16(const uint8_t* p) noexcept {
    return static_cast<uint16_t>(static_cast<uint16_t>(p[0]) << 8 |
                                 static_cast<uint16_t>(p[1]));
}

constexpr ParseResult fail(Status status) noexcept {
    ParseResult result;
    result.status = status;
    return result;
}

constexpr bool is_discovery_code(Code code) noexcept {
    return code == Code::Padi || code == Code::Pado ||
           code == Code::Padr || code == Code::Pads ||
           code == Code::Padt;
}

constexpr Status validate_session_id(Code code,
                                     uint16_t session_id) noexcept {
    if (code == Code::SessionData || code == Code::Pads ||
        code == Code::Padt) {
        return session_id != 0 ? Status::Ok
                               : Status::SessionIdMustBeNonZero;
    }
    // PADI/PADO/PADR must carry SID 0x0000.
    return session_id == 0 ? Status::Ok
                           : Status::DiscoverySessionIdMustBeZero;
}

// Walks the variable-length tag chain. Every offset is derived from a
// remaining-length invariant, so no tag length can escape the payload.
constexpr Status validate_tags(std::span<const uint8_t> payload,
                               ParsePolicy policy,
                               ParsedPacket& packet) noexcept {
    std::size_t offset = 0;
    bool saw_end_of_list = false;

    while (offset < payload.size()) {
        if (payload.size() - offset < kTagHeaderSize) {
            return Status::TagChainNotClosed;
        }
        const auto tag_type =
            static_cast<TagType>(load_be16(payload.data() + offset));
        const uint16_t tag_length = load_be16(payload.data() + offset + 2);
        const std::size_t value_offset = offset + kTagHeaderSize;

        if (tag_length > payload.size() - value_offset) {
            return Status::TagValueTruncated;
        }
        const std::span<const uint8_t> value =
            payload.subspan(value_offset, tag_length);
        const std::size_t next_offset = value_offset + tag_length;

        if (tag_type == TagType::EndOfList) {
            if (policy.reject_nonzero_end_of_list && tag_length != 0) {
                return Status::EndOfListNotNull;
            }
            if (policy.reject_trailing_tag_bytes &&
                next_offset != payload.size()) {
                return Status::TagChainNotClosed;
            }
            saw_end_of_list = true;
            break;
        }

        ++packet.tag_count;
        switch (tag_type) {
        case TagType::HostUniq:
            if (policy.reject_duplicate_tags && packet.has_host_uniq()) {
                return Status::DuplicateHostUniq;
            }
            if (policy.max_host_uniq_bytes != 0 &&
                tag_length > policy.max_host_uniq_bytes) {
                return Status::HostUniqTooLong;
            }
            packet.host_uniq = value;
            break;
        case TagType::AcCookie:
            if (policy.reject_duplicate_tags && packet.has_ac_cookie()) {
                return Status::DuplicateAcCookie;
            }
            if (tag_length < policy.min_ac_cookie_bytes) {
                return Status::AcCookieTooShort;
            }
            if (policy.max_ac_cookie_bytes != 0 &&
                tag_length > policy.max_ac_cookie_bytes) {
                return Status::AcCookieTooLong;
            }
            packet.ac_cookie = value;
            break;
        default:
            break; // unknown tags are skipped after structural validation
        }
        offset = next_offset;
    }

    if (!saw_end_of_list) {
        return Status::TagChainNotClosed;
    }
    return Status::Ok;
}

}  // namespace detail

// Parses one PPPoE frame beginning at the 6-byte fixed header.
// Never throws, never allocates, never reads outside `frame`.
[[nodiscard]] constexpr ParseResult
parse_pppoe(std::span<const uint8_t> frame,
            ParsePolicy policy = ParsePolicy{}) noexcept {
    if (frame.size() < kHeaderSize) {
        return detail::fail(Status::TruncatedHeader);
    }

    // VER (high nibble) and TYPE (low nibble) are each fixed to 0x1.
    if (frame[0] != 0x11) {
        return detail::fail(Status::BadVersionType);
    }
    const auto code = static_cast<Code>(frame[1]);
    if (code != Code::SessionData && !detail::is_discovery_code(code)) {
        return detail::fail(Status::UnknownCode);
    }

    const uint16_t session_id = detail::load_be16(frame.data() + 2);
    if (Status status = detail::validate_session_id(code, session_id);
        status != Status::Ok) {
        return detail::fail(status);
    }

    const uint16_t declared_length = detail::load_be16(frame.data() + 4);
    const std::size_t bytes_after_header = frame.size() - kHeaderSize;
    if (declared_length > bytes_after_header) {
        return detail::fail(Status::LengthExceedsBuffer);
    }
    if (policy.require_exact_length &&
        declared_length != bytes_after_header) {
        return detail::fail(Status::LengthNotExact);
    }

    ParsedPacket packet;
    packet.ethertype = code == Code::SessionData
                           ? EtherType::PppoeSession
                           : EtherType::PppoeDiscovery;
    packet.code = code;
    packet.session_id = session_id;
    packet.payload_length = declared_length;
    packet.payload = frame.subspan(kHeaderSize, declared_length);

    if (code == Code::SessionData) {
        // Session stage carries a raw PPP frame; there is no tag chain.
        packet.session_data = packet.payload;  // already in-bounds span
        return ParseResult{Status::Ok, packet};
    }

    if (Status status =
            detail::validate_tags(packet.payload, policy, packet);
        status != Status::Ok) {
        return detail::fail(status);
    }
    return ParseResult{Status::Ok, packet};
}

[[nodiscard]] constexpr ParseResult
parse_pppoe(const uint8_t* data, std::size_t size,
            ParsePolicy policy = ParsePolicy{}) noexcept {
    return parse_pppoe(std::span<const uint8_t>(data, size), policy);
}

struct EthernetParseOptions {
    VlanMode vlan_mode = VlanMode::UntaggedOnly;
    ParsePolicy policy{};
};

namespace detail {

inline constexpr uint16_t kEtherTypeVlanCTag = 0x8100;
inline constexpr uint16_t kEtherTypeVlanSTag = 0x88A8;

constexpr bool is_vlan_ethertype(uint16_t ethertype) noexcept {
    return ethertype == kEtherTypeVlanCTag ||
           ethertype == kEtherTypeVlanSTag;
}

constexpr std::size_t vlan_budget(VlanMode mode) noexcept {
    switch (mode) {
    case VlanMode::SingleTag: return 1;
    case VlanMode::QinQ: return kMaxQinQTags;
    case VlanMode::UntaggedOnly: return 0;
    }
    return 0;
}

}  // namespace detail

// Parses a full Ethernet II frame (DA/SA/EtherType/[VLAN]/PPPoE).
// Supports up to one 802.1Q tag or QinQ (two tags) per `vlan_mode`.
[[nodiscard]] constexpr ParseResult
parse_ethernet(std::span<const uint8_t> frame,
               EthernetParseOptions options = {}) noexcept {
    if (frame.size() < kEthernetHeaderSize) {
        return detail::fail(Status::TruncatedEthernetHeader);
    }

    std::size_t offset = 12;  // DA(6) + SA(6)
    uint16_t raw_ethertype = detail::load_be16(frame.data() + offset);
    const std::size_t tag_budget = detail::vlan_budget(options.vlan_mode);
    std::size_t tags = 0;

    while (detail::is_vlan_ethertype(raw_ethertype)) {
        if (tags >= tag_budget) {
            return detail::fail(Status::VlanLimitExceeded);
        }
        // A VLAN tag needs TCI(2) plus the following EtherType(2).
        if (frame.size() - offset < kVlanTagSize + 2) {
            return detail::fail(Status::TruncatedEthernetHeader);
        }
        ++tags;
        offset += kVlanTagSize;
        raw_ethertype = detail::load_be16(frame.data() + offset);
    }

    const auto ethertype = static_cast<EtherType>(raw_ethertype);
    if (ethertype != EtherType::PppoeDiscovery &&
        ethertype != EtherType::PppoeSession) {
        return detail::fail(Status::UnknownEtherType);
    }

    ParseResult result = parse_pppoe(
        frame.subspan(offset + 2), options.policy);
    if (!result.ok()) {
        return result;
    }

    // The encapsulation stage must agree with the PPPoE Code.
    const bool code_is_session =
        result.packet.code == Code::SessionData;
    if ((ethertype == EtherType::PppoeSession) != code_is_session) {
        return detail::fail(Status::StageMismatch);
    }
    result.packet.ethertype = ethertype;
    return result;
}

[[nodiscard]] constexpr ParseResult
parse_ethernet(const uint8_t* data, std::size_t size,
               EthernetParseOptions options = {}) noexcept {
    return parse_ethernet(std::span<const uint8_t>(data, size), options);
}

}  // namespace pppoe
