#pragma once

#include "erps/types.hpp"

#include <array>
#include <cstddef>
#include <cstdint>

namespace erps {

inline constexpr std::uint16_t kRapsEtherType = 0x8902u;
inline constexpr std::uint8_t kRapsOpCode = 0x28u;
inline constexpr std::uint8_t kRapsTlvOffset = 0x20u;
inline constexpr std::uint8_t kRapsVersionV1 = 0x00u;
inline constexpr std::uint8_t kRapsVersionV2 = 0x01u;
inline constexpr std::uint8_t kRapsMel = 0x00u;

inline constexpr std::size_t kRapsSpecificInfoSize = 32;
inline constexpr std::size_t kRapsFrameSize = 14 + 4 + kRapsSpecificInfoSize;  // 50
inline constexpr std::size_t kMaxEthernetFrameSize = 1518;

inline constexpr std::array<std::uint8_t, 6> kRapsDestinationPrefix = {
    0x01u, 0x19u, 0xA7u, 0x00u, 0x00u, 0x00u
};

// Bit assignments in the R-APS status octet.
inline constexpr std::uint8_t kRapsStatusRb = 0x80u;
inline constexpr std::uint8_t kRapsStatusDnf = 0x40u;
inline constexpr std::uint8_t kRapsStatusBprV2 = 0x20u;
inline constexpr std::uint8_t kRapsStatusReservedV1 = 0x3Fu;
inline constexpr std::uint8_t kRapsStatusReservedV2 = 0x1Fu;

struct RapsPdu {
    std::uint8_t mel = kRapsMel;
    std::uint8_t version = kRapsVersionV2;
    Request request = Request::Nr;
    std::uint8_t sub_code = 0;
    bool rb = false;
    bool dnf = false;
    bool bpr = false;
    MacAddress node_id{};
    std::array<std::uint8_t, 24> reserved2{};
    std::uint8_t flags = 0x00u;
};

struct RapsFrame {
    MacAddress destination{};
    MacAddress source{};
    RapsPdu pdu{};
};

enum class DecodeError : std::uint8_t {
    None = 0,
    TooShort,
    TooLong,
    BadEtherType,
    BadDestination,
    BadSource,
    BadVersion,
    BadOpCode,
    BadTlvOffset,
    BadFlags,
    InvalidRequest,
    BadSubCode,
    BadStatusReserved,
    BadReserved2
};

const char* toString(DecodeError error) noexcept;

struct DecodeResult {
    bool ok = false;
    DecodeError error = DecodeError::None;
    RapsFrame frame{};
};

class Codec {
public:
    struct Options {
        // Last octet of 01-19-A7-00-00-xx.  G.8032 defaults to 0x01.
        std::uint8_t ring_id = 0x01;
        bool require_v2 = true;
        // G.8032 says the Flags field is ignored on reception.  Set this to
        // true for a strict lab decoder that treats non-zero Flags as bad.
        bool reject_nonzero_flags = false;
        // Reserved fields are also ignored by G.8032.  Optional strict mode
        // rejects non-zero reserved bits/octets.
        bool reject_nonzero_reserved = false;
    };

    Codec() = default;
    explicit Codec(Options options) : options_(options) {}

    std::array<std::uint8_t, kRapsFrameSize> encode(const RapsPdu& pdu) const noexcept;
    std::array<std::uint8_t, kRapsFrameSize> encode(
        const RapsPdu& pdu, const MacAddress& source) const noexcept;

    // Decodes a complete Ethernet frame (including the 14-byte L2 header).
    // Frames larger than the R-APS fixed part are accepted as padded/TLV
    // carrying frames up to the Ethernet maximum.
    DecodeResult decode(const std::uint8_t* data, std::size_t length) const noexcept;
    DecodeResult decode(const std::array<std::uint8_t, kRapsFrameSize>& frame) const noexcept;

    const Options& options() const noexcept { return options_; }

private:
    Options options_{};
};

}  // namespace erps
