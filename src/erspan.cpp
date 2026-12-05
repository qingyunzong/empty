#include "erspan/erspan.hpp"

#include <algorithm>
#include <iterator>
#include <limits>
#include <stdexcept>
#include <utility>

namespace erspan {
namespace {

constexpr std::size_t kGreBaseLength = 4;
constexpr std::size_t kGreChecksumLength = 4;
constexpr std::size_t kGreKeyLength = 4;
constexpr std::size_t kGreSequenceLength = 4;
constexpr std::size_t kTypeIIHeaderLength = 8;
constexpr std::size_t kTypeIIIHeaderLength = 12;
constexpr std::size_t kPlatformSubheaderLength = 8;
constexpr std::uint32_t kHalfSequenceSpace = 0x80000000U;
constexpr std::uint64_t kPlatformInfoMask = (std::uint64_t{1} << 58U) - 1U;
constexpr std::uint32_t kPlatformSpecificMask =
    (std::uint32_t{1} << 26U) - 1U;
constexpr std::uint64_t kNanosecondsPerSecond = 1000000000ULL;

[[nodiscard]] std::uint16_t read_be16(const std::uint8_t* data) noexcept {
    return static_cast<std::uint16_t>(
        (static_cast<std::uint16_t>(data[0]) << 8U) |
        static_cast<std::uint16_t>(data[1]));
}

[[nodiscard]] std::uint32_t read_be32(const std::uint8_t* data) noexcept {
    return (static_cast<std::uint32_t>(data[0]) << 24U) |
           (static_cast<std::uint32_t>(data[1]) << 16U) |
           (static_cast<std::uint32_t>(data[2]) << 8U) |
           static_cast<std::uint32_t>(data[3]);
}

[[nodiscard]] std::uint64_t read_be64(const std::uint8_t* data) noexcept {
    return (static_cast<std::uint64_t>(read_be32(data)) << 32U) |
           static_cast<std::uint64_t>(read_be32(data + 4));
}

void write_be16(std::uint8_t* data, std::uint16_t value) noexcept {
    data[0] = static_cast<std::uint8_t>(value >> 8U);
    data[1] = static_cast<std::uint8_t>(value);
}

void write_be32(std::uint8_t* data, std::uint32_t value) noexcept {
    data[0] = static_cast<std::uint8_t>(value >> 24U);
    data[1] = static_cast<std::uint8_t>(value >> 16U);
    data[2] = static_cast<std::uint8_t>(value >> 8U);
    data[3] = static_cast<std::uint8_t>(value);
}

void write_be64(std::uint8_t* data, std::uint64_t value) noexcept {
    write_be32(data, static_cast<std::uint32_t>(value >> 32U));
    write_be32(data + 4, static_cast<std::uint32_t>(value));
}

[[nodiscard]] DecodeResult make_error(DecodeError error,
                                      const char* message) {
    DecodeResult result;
    result.error = error;
    result.message = message;
    return result;
}

[[nodiscard]] bool fits(std::size_t offset, std::size_t needed,
                        std::size_t size) noexcept {
    return offset <= size && needed <= size - offset;
}

[[nodiscard]] std::uint16_t expected_protocol(const Packet& packet) {
    if (packet.type_ii.has_value() == packet.type_iii.has_value()) {
        throw std::invalid_argument(
            "exactly one ERSPAN header variant is required");
    }
    return packet.type_ii.has_value() ? kGreProtocolTypeII
                                      : kGreProtocolTypeIII;
}

void require_range(std::uint64_t value, std::uint64_t maximum,
                   const char* name) {
    if (value > maximum) {
        throw std::invalid_argument(std::string(name) + " is out of range");
    }
}

[[nodiscard]] std::uint64_t timestamp_multiplier(
    TimestampGranularity granularity) noexcept {
    switch (granularity) {
        case TimestampGranularity::HundredMicroseconds:
            return 100000ULL;
        case TimestampGranularity::HundredNanoseconds:
            return 100ULL;
        case TimestampGranularity::Ieee1588:
            return 0ULL;
        case TimestampGranularity::Nanoseconds:
            return 1ULL;
    }
    return 0ULL;
}

[[nodiscard]] std::uint16_t packet_session_id(const Packet& packet) {
    if (packet.type_ii.has_value()) {
        return packet.type_ii->session_id;
    }
    if (packet.type_iii.has_value()) {
        return packet.type_iii->session_id;
    }
    throw std::invalid_argument("packet has no ERSPAN header");
}

}  // namespace

std::uint16_t internet_checksum(const std::uint8_t* data,
                                std::size_t size) noexcept {
    if (data == nullptr) {
        return 0xFFFFU;
    }

    std::uint32_t sum = 0;
    std::size_t offset = 0;
    while (offset + 1U < size) {
        sum += static_cast<std::uint32_t>(read_be16(data + offset));
        offset += 2U;
    }
    if (offset < size) {
        sum += static_cast<std::uint32_t>(data[offset]) << 8U;
    }
    while ((sum >> 16U) != 0U) {
        sum = (sum & 0xFFFFU) + (sum >> 16U);
    }
    return static_cast<std::uint16_t>(~sum);
}

std::uint64_t PlatformSubheader::to_raw() const noexcept {
    return (static_cast<std::uint64_t>(platform_id & 0x3FU) << 58U) |
           (static_cast<std::uint64_t>(timestamp_upper & 0xFFFFFFFFU)
            << 26U) |
           static_cast<std::uint64_t>(platform_specific & kPlatformSpecificMask);
}

PlatformSubheader PlatformSubheader::from_raw(std::uint64_t raw) noexcept {
    PlatformSubheader result;
    result.platform_id = static_cast<std::uint8_t>((raw >> 58U) & 0x3FU);
    result.timestamp_upper =
        static_cast<std::uint32_t>(((raw & kPlatformInfoMask) >> 26U) &
                                   0xFFFFFFFFU);
    result.platform_specific =
        static_cast<std::uint32_t>(raw & kPlatformSpecificMask);
    return result;
}

Bytes encode(const Packet& packet) {
    const std::uint16_t protocol = expected_protocol(packet);
    if (packet.gre.protocol_type != 0 &&
        packet.gre.protocol_type != protocol) {
        throw std::invalid_argument(
            "GRE protocol type does not match ERSPAN version");
    }
    if (packet.gre.reserved1 != 0) {
        throw std::invalid_argument("GRE checksum reserved field must be zero");
    }

    bool needs_platform = false;
    std::size_t erspan_header_length = 0;
    if (packet.type_ii.has_value()) {
        const TypeIIHeader& header = *packet.type_ii;
        if (header.version != 1U) {
            throw std::invalid_argument("ERSPAN Type II version must be 1");
        }
        require_range(header.vlan, 0xFFFU, "Type II VLAN");
        require_range(header.cos, 0x7U, "Type II COS");
        require_range(header.encap, 0x3U, "Type II encapsulation");
        require_range(header.session_id, 0x3FFU, "Type II session ID");
        require_range(header.index, 0xFFFFFU, "Type II index");
        require_range(header.reserved, 0xFFFU, "Type II reserved");
        if (packet.platform.has_value()) {
            throw std::invalid_argument(
                "Type II cannot carry a platform subheader");
        }
        erspan_header_length = kTypeIIHeaderLength;
    } else {
        const TypeIIIHeader& header = *packet.type_iii;
        if (header.version != 2U) {
            throw std::invalid_argument("ERSPAN Type III version must be 2");
        }
        require_range(header.vlan, 0xFFFU, "Type III VLAN");
        require_range(header.cos, 0x7U, "Type III COS");
        require_range(static_cast<std::uint8_t>(header.bso), 0x3U,
                      "Type III BSO");
        require_range(header.session_id, 0x3FFU, "Type III session ID");
        require_range(header.ft, 0x1FU, "Type III frame type");
        require_range(header.hw_id, 0x3FU, "Type III hardware ID");
        needs_platform = header.o;
        if (needs_platform && !packet.platform.has_value()) {
            throw std::invalid_argument(
                "Type III O bit requires a platform subheader");
        }
        if (!needs_platform && packet.platform.has_value()) {
            throw std::invalid_argument(
                "Type III O bit is clear but a platform subheader is present");
        }
        if (needs_platform) {
            require_range(packet.platform->platform_id, 0x3FU,
                          "Type III platform ID");
            require_range(packet.platform->platform_specific,
                          kPlatformSpecificMask,
                          "Type III platform-specific information");
        }
        erspan_header_length = kTypeIIIHeaderLength +
                               (needs_platform ? kPlatformSubheaderLength : 0U);
    }

    std::size_t gre_header_length = kGreBaseLength;
    if (packet.gre.checksum_present) {
        gre_header_length += kGreChecksumLength;
    }
    if (packet.gre.key_present) {
        gre_header_length += kGreKeyLength;
    }
    if (packet.gre.sequence_present) {
        gre_header_length += kGreSequenceLength;
    }

    Bytes output;
    output.reserve(gre_header_length + erspan_header_length +
                   packet.payload.size());

    std::uint16_t flags = 0;
    if (packet.gre.checksum_present) {
        flags = static_cast<std::uint16_t>(flags | 0x8000U);
    }
    if (packet.gre.key_present) {
        flags = static_cast<std::uint16_t>(flags | 0x2000U);
    }
    if (packet.gre.sequence_present) {
        flags = static_cast<std::uint16_t>(flags | 0x1000U);
    }

    const std::size_t start = output.size();
    output.resize(gre_header_length, 0U);
    write_be16(output.data() + start, flags);
    write_be16(output.data() + start + 2U, protocol);

    std::size_t offset = start + kGreBaseLength;
    if (packet.gre.checksum_present) {
        offset += kGreChecksumLength;
    }
    if (packet.gre.key_present) {
        write_be32(output.data() + offset, packet.gre.key);
        offset += kGreKeyLength;
    }
    if (packet.gre.sequence_present) {
        write_be32(output.data() + offset, packet.gre.sequence_number);
        offset += kGreSequenceLength;
    }

    if (packet.type_ii.has_value()) {
        const TypeIIHeader& header = *packet.type_ii;
        const std::uint32_t first =
            (static_cast<std::uint32_t>(header.version & 0x0FU) << 28U) |
            (static_cast<std::uint32_t>(header.vlan & 0xFFFU) << 16U) |
            (static_cast<std::uint32_t>(header.cos & 0x07U) << 13U) |
            (static_cast<std::uint32_t>(header.encap & 0x03U) << 11U) |
            (static_cast<std::uint32_t>(header.truncated) << 10U) |
            static_cast<std::uint32_t>(header.session_id & 0x03FFU);
        const std::uint32_t second =
            (static_cast<std::uint32_t>(header.reserved & 0x0FFFU) << 20U) |
            static_cast<std::uint32_t>(header.index & 0xFFFFFU);

        output.resize(output.size() + kTypeIIHeaderLength, 0U);
        write_be32(output.data() + offset, first);
        write_be32(output.data() + offset + 4U, second);
        offset += kTypeIIHeaderLength;
    } else {
        const TypeIIIHeader& header = *packet.type_iii;
        const std::uint32_t first =
            (static_cast<std::uint32_t>(header.version & 0x0FU) << 28U) |
            (static_cast<std::uint32_t>(header.vlan & 0xFFFU) << 16U) |
            (static_cast<std::uint32_t>(header.cos & 0x07U) << 13U) |
            (static_cast<std::uint32_t>(
                 static_cast<std::uint8_t>(header.bso) & 0x03U)
             << 11U) |
            (static_cast<std::uint32_t>(header.truncated) << 10U) |
            static_cast<std::uint32_t>(header.session_id & 0x03FFU);
        const std::uint32_t metadata =
            (static_cast<std::uint32_t>(header.sgt) << 16U) |
            (static_cast<std::uint32_t>(header.p) << 15U) |
            (static_cast<std::uint32_t>(header.ft & 0x1FU) << 10U) |
            (static_cast<std::uint32_t>(header.hw_id & 0x3FU) << 4U) |
            (static_cast<std::uint32_t>(
                 static_cast<std::uint8_t>(header.direction) & 0x01U)
             << 3U) |
            (static_cast<std::uint32_t>(
                 static_cast<std::uint8_t>(header.gra) & 0x03U)
             << 1U) |
            static_cast<std::uint32_t>(header.o);

        output.resize(output.size() + kTypeIIIHeaderLength, 0U);
        write_be32(output.data() + offset, first);
        write_be32(output.data() + offset + 4U, header.timestamp);
        write_be32(output.data() + offset + 8U, metadata);
        offset += kTypeIIIHeaderLength;

        if (needs_platform) {
            output.resize(output.size() + kPlatformSubheaderLength, 0U);
            write_be64(output.data() + offset,
                       packet.platform->to_raw());
            offset += kPlatformSubheaderLength;
        }
    }

    output.insert(output.end(), packet.payload.begin(), packet.payload.end());

    if (packet.gre.checksum_present) {
        const std::uint16_t checksum =
            internet_checksum(output.data(), output.size());
        write_be16(output.data() + start + 4U, checksum);
    }
    return output;
}

DecodeResult decode(const std::uint8_t* data, std::size_t size,
                    bool verify_checksum) {
    if (data == nullptr || size < kGreBaseLength) {
        return make_error(DecodeError::Truncated, "truncated GRE header");
    }

    const std::uint16_t flags = read_be16(data);
    if ((flags & 0x0007U) != 0U) {
        return make_error(DecodeError::UnsupportedGreVersion,
                          "GRE version must be zero");
    }
    if ((flags & 0x4000U) != 0U) {
        return make_error(DecodeError::UnsupportedGreRouting,
                          "GRE routing is not supported");
    }
    if ((flags & 0x0FF8U) != 0U) {
        return make_error(DecodeError::NonZeroGreReserved,
                          "GRE reserved bits are non-zero");
    }

    Packet packet;
    packet.gre.checksum_present = (flags & 0x8000U) != 0U;
    packet.gre.key_present = (flags & 0x2000U) != 0U;
    packet.gre.sequence_present = (flags & 0x1000U) != 0U;
    packet.gre.protocol_type = read_be16(data + 2U);

    std::size_t offset = kGreBaseLength;
    if (packet.gre.checksum_present) {
        if (!fits(offset, kGreChecksumLength, size)) {
            return make_error(DecodeError::Truncated,
                              "truncated GRE checksum field");
        }
        packet.gre.checksum = read_be16(data + offset);
        packet.gre.reserved1 = read_be16(data + offset + 2U);
        if (packet.gre.reserved1 != 0U) {
            return make_error(DecodeError::NonZeroGreReserved,
                              "GRE checksum reserved field is non-zero");
        }
        if (verify_checksum &&
            internet_checksum(data, size) != 0U) {
            return make_error(DecodeError::BadGreChecksum,
                              "GRE checksum verification failed");
        }
        offset += kGreChecksumLength;
    }
    if (packet.gre.key_present) {
        if (!fits(offset, kGreKeyLength, size)) {
            return make_error(DecodeError::Truncated, "truncated GRE key");
        }
        packet.gre.key = read_be32(data + offset);
        offset += kGreKeyLength;
    }
    if (packet.gre.sequence_present) {
        if (!fits(offset, kGreSequenceLength, size)) {
            return make_error(DecodeError::Truncated,
                              "truncated GRE sequence number");
        }
        packet.gre.sequence_number = read_be32(data + offset);
        offset += kGreSequenceLength;
    }

    if (packet.gre.protocol_type == kGreProtocolTypeII) {
        if (!fits(offset, kTypeIIHeaderLength, size)) {
            return make_error(DecodeError::Truncated,
                              "truncated ERSPAN Type II header");
        }

        const std::uint32_t first = read_be32(data + offset);
        const std::uint32_t second = read_be32(data + offset + 4U);
        TypeIIHeader header;
        header.version = static_cast<std::uint8_t>((first >> 28U) & 0x0FU);
        if (header.version != 1U) {
            return make_error(DecodeError::InvalidTypeIIVersion,
                              "ERSPAN Type II version must be 1");
        }
        header.vlan = static_cast<std::uint16_t>((first >> 16U) & 0x0FFFU);
        header.cos = static_cast<std::uint8_t>((first >> 13U) & 0x07U);
        header.encap = static_cast<std::uint8_t>((first >> 11U) & 0x03U);
        header.truncated = ((first >> 10U) & 0x01U) != 0U;
        header.session_id = static_cast<std::uint16_t>(first & 0x03FFU);
        header.reserved = static_cast<std::uint16_t>((second >> 20U) & 0x0FFFU);
        header.index = second & 0xFFFFFU;
        packet.type_ii = header;
        offset += kTypeIIHeaderLength;
    } else if (packet.gre.protocol_type == kGreProtocolTypeIII) {
        if (!fits(offset, kTypeIIIHeaderLength, size)) {
            return make_error(DecodeError::Truncated,
                              "truncated ERSPAN Type III header");
        }

        const std::uint32_t first = read_be32(data + offset);
        const std::uint32_t metadata = read_be32(data + offset + 8U);
        TypeIIIHeader header;
        header.version = static_cast<std::uint8_t>((first >> 28U) & 0x0FU);
        if (header.version != 2U) {
            return make_error(DecodeError::InvalidTypeIIIVersion,
                              "ERSPAN Type III version must be 2");
        }
        header.vlan = static_cast<std::uint16_t>((first >> 16U) & 0x0FFFU);
        header.cos = static_cast<std::uint8_t>((first >> 13U) & 0x07U);
        header.bso = static_cast<BsoIntegrity>(
            static_cast<std::uint8_t>((first >> 11U) & 0x03U));
        header.truncated = ((first >> 10U) & 0x01U) != 0U;
        header.session_id = static_cast<std::uint16_t>(first & 0x03FFU);
        header.timestamp = read_be32(data + offset + 4U);
        header.sgt = static_cast<std::uint16_t>((metadata >> 16U) & 0xFFFFU);
        header.p = ((metadata >> 15U) & 0x01U) != 0U;
        header.ft = static_cast<std::uint8_t>((metadata >> 10U) & 0x1FU);
        header.hw_id = static_cast<std::uint8_t>((metadata >> 4U) & 0x3FU);
        header.direction = static_cast<Direction>(
            static_cast<std::uint8_t>((metadata >> 3U) & 0x01U));
        header.gra = static_cast<TimestampGranularity>(
            static_cast<std::uint8_t>((metadata >> 1U) & 0x03U));
        header.o = (metadata & 0x01U) != 0U;
        offset += kTypeIIIHeaderLength;

        if (header.o) {
            if (!fits(offset, kPlatformSubheaderLength, size)) {
                return make_error(DecodeError::Truncated,
                                  "truncated ERSPAN platform subheader");
            }
            packet.platform =
                PlatformSubheader::from_raw(read_be64(data + offset));
            offset += kPlatformSubheaderLength;
        }
        packet.type_iii = header;
    } else {
        return make_error(DecodeError::UnsupportedProtocol,
                          "unsupported GRE protocol type");
    }

    packet.payload.assign(data + offset, data + size);
    DecodeResult result;
    result.packet = std::move(packet);
    return result;
}

DecodeResult decode(const Bytes& bytes, bool verify_checksum) {
    return decode(bytes.data(), bytes.size(), verify_checksum);
}

TimestampNs ieee1588_to_ns(std::uint32_t seconds,
                           std::uint32_t nanoseconds) noexcept {
    const std::uint64_t base =
        static_cast<std::uint64_t>(seconds) * kNanosecondsPerSecond;
    return base + static_cast<std::uint64_t>(nanoseconds);
}

std::optional<TimestampNs> TimestampNormalizer::normalize(
    std::uint32_t raw, TimestampGranularity granularity) {
    if (granularity == TimestampGranularity::Ieee1588) {
        return std::nullopt;
    }

    const std::uint64_t multiplier = timestamp_multiplier(granularity);
    if (!initialized_ || granularity_ != granularity) {
        initialized_ = true;
        granularity_ = granularity;
        last_raw_ = raw;
        unwrapped_raw_ = static_cast<std::uint64_t>(raw);
        return unwrapped_raw_ * multiplier;
    }

    const std::uint32_t forward = raw - last_raw_;
    if (forward == 0U) {
        return unwrapped_raw_ * multiplier;
    }
    if (forward < kHalfSequenceSpace) {
        unwrapped_raw_ += static_cast<std::uint64_t>(forward);
        last_raw_ = raw;
        return unwrapped_raw_ * multiplier;
    }

    const std::uint32_t backward = last_raw_ - raw;
    if (backward < kHalfSequenceSpace &&
        backward <= unwrapped_raw_) {
        return (unwrapped_raw_ - static_cast<std::uint64_t>(backward)) *
               multiplier;
    }
    return std::nullopt;
}

std::optional<TimestampNs> TimestampNormalizer::normalize(
    const TypeIIIHeader& header, const PlatformSubheader* platform) {
    if (header.gra == TimestampGranularity::Ieee1588) {
        if (platform == nullptr) {
            return std::nullopt;
        }
        return ieee1588_to_ns(platform->timestamp_upper, header.timestamp);
    }
    return normalize(header.timestamp, header.gra);
}

void TimestampNormalizer::reset() noexcept {
    initialized_ = false;
    granularity_ = TimestampGranularity::HundredMicroseconds;
    last_raw_ = 0;
    unwrapped_raw_ = 0;
}

IpAddress::IpAddress(std::uint32_t ipv4_host_order) noexcept : length(4) {
    bytes[0] = static_cast<std::uint8_t>(ipv4_host_order >> 24U);
    bytes[1] = static_cast<std::uint8_t>(ipv4_host_order >> 16U);
    bytes[2] = static_cast<std::uint8_t>(ipv4_host_order >> 8U);
    bytes[3] = static_cast<std::uint8_t>(ipv4_host_order);
}

IpAddress IpAddress::ipv4(std::uint32_t ipv4_host_order) noexcept {
    return IpAddress(ipv4_host_order);
}

IpAddress IpAddress::ipv4(
    const std::array<std::uint8_t, 4>& address) noexcept {
    IpAddress result;
    result.length = 4;
    result.bytes[0] = address[0];
    result.bytes[1] = address[1];
    result.bytes[2] = address[2];
    result.bytes[3] = address[3];
    return result;
}

IpAddress IpAddress::ipv6(
    const std::array<std::uint8_t, 16>& address) noexcept {
    IpAddress result;
    result.length = 16;
    result.bytes = address;
    return result;
}

std::string IpAddress::to_string() const {
    if (length == 4U) {
        return std::to_string(static_cast<unsigned>(bytes[0])) + "." +
               std::to_string(static_cast<unsigned>(bytes[1])) + "." +
               std::to_string(static_cast<unsigned>(bytes[2])) + "." +
               std::to_string(static_cast<unsigned>(bytes[3]));
    }

    static constexpr char kHex[] = "0123456789abcdef";
    std::string result;
    result.reserve(39U);
    for (std::size_t index = 0; index < 16U; ++index) {
        const std::uint8_t value = bytes[index];
        result.push_back(kHex[(value >> 4U) & 0x0FU]);
        result.push_back(kHex[value & 0x0FU]);
        if ((index % 2U) == 1U && index != 15U) {
            result.push_back(':');
        }
    }
    return result;
}

bool IpAddress::operator==(const IpAddress& other) const noexcept {
    return length == other.length &&
           std::equal(bytes.begin(), bytes.begin() + length,
                      other.bytes.begin());
}

bool IpAddress::operator!=(const IpAddress& other) const noexcept {
    return !(*this == other);
}

bool IpAddress::operator<(const IpAddress& other) const noexcept {
    if (length != other.length) {
        return length < other.length;
    }
    return std::lexicographical_compare(bytes.begin(), bytes.begin() + length,
                                        other.bytes.begin(),
                                        other.bytes.begin() + other.length);
}

bool SessionKey::operator==(const SessionKey& other) const noexcept {
    return source_ip == other.source_ip && session_id == other.session_id;
}

bool SessionKey::operator!=(const SessionKey& other) const noexcept {
    return !(*this == other);
}

bool SessionKey::operator<(const SessionKey& other) const noexcept {
    if (source_ip < other.source_ip) {
        return true;
    }
    if (other.source_ip < source_ip) {
        return false;
    }
    return session_id < other.session_id;
}

ReorderEngine::ReorderEngine(ReorderConfig config) : config_(config) {
    if (config_.max_buffered_frames == 0U) {
        throw std::invalid_argument(
            "max_buffered_frames must be greater than zero");
    }
    if (config_.max_sequence_distance >= kHalfSequenceSpace) {
        throw std::invalid_argument(
            "max_sequence_distance must be less than 2^31");
    }
}

std::vector<ReorderedFrame> ReorderEngine::push(ReorderInput input) {
    SessionState& state = sessions_[input.session];
    return push_impl(state, std::move(input));
}

std::vector<ReorderedFrame> ReorderEngine::push(
    IpAddress source_ip, std::uint16_t session_id,
    std::uint32_t sequence_number, Bytes payload,
    std::optional<TimestampNs> timestamp_ns) {
    ReorderInput input;
    input.session.source_ip = std::move(source_ip);
    input.session.session_id = session_id;
    input.sequence_number = sequence_number;
    input.timestamp_ns = timestamp_ns;
    input.payload = std::move(payload);
    return push(std::move(input));
}

std::vector<ReorderedFrame> ReorderEngine::push(
    const Packet& packet, IpAddress source_ip,
    std::optional<TimestampNs> timestamp_ns) {
    if (!packet.gre.sequence_present) {
        throw std::invalid_argument(
            "ERSPAN packet has no GRE sequence number");
    }

    ReorderInput input;
    input.session.source_ip = std::move(source_ip);
    input.session.session_id = packet_session_id(packet);
    input.sequence_number = packet.gre.sequence_number;
    input.timestamp_ns = timestamp_ns;
    input.payload = packet.payload;
    return push(std::move(input));
}

std::vector<ReorderedFrame> ReorderEngine::push_impl(
    SessionState& state, ReorderInput input) {
    std::vector<ReorderedFrame> output;
    state.counters.received_packets += 1U;

    if (!state.initialized) {
        state.initialized = true;
        state.next_expected = input.sequence_number;
    }

    const std::uint32_t distance =
        input.sequence_number - state.next_expected;
    if (distance >= kHalfSequenceSpace) {
        state.counters.duplicate_packets += 1U;
        return output;
    }

    if (distance == 0U) {
        ReorderedFrame frame;
        frame.session = input.session;
        frame.sequence_number = input.sequence_number;
        frame.timestamp_ns = input.timestamp_ns;
        frame.payload = std::move(input.payload);

        state.next_expected = input.sequence_number + 1U;
        state.counters.delivered_packets += 1U;
        output.push_back(std::move(frame));
        drain_contiguous(state, output);
        return output;
    }

    if (state.buffered.find(input.sequence_number) != state.buffered.end()) {
        state.counters.duplicate_packets += 1U;
        return output;
    }

    if (distance > config_.max_sequence_distance) {
        while (!state.buffered.empty()) {
            force_oldest(state, output);
        }
        const std::uint32_t gap =
            input.sequence_number - state.next_expected;
        if (gap >= kHalfSequenceSpace) {
            state.counters.duplicate_packets += 1U;
            return output;
        }
        if (gap != 0U) {
            state.counters.lost_packets += static_cast<std::uint64_t>(gap);
            state.counters.gap_events += 1U;
        }

        ReorderedFrame frame;
        frame.session = input.session;
        frame.sequence_number = input.sequence_number;
        frame.timestamp_ns = input.timestamp_ns;
        frame.payload = std::move(input.payload);

        state.next_expected = input.sequence_number + 1U;
        state.counters.delivered_packets += 1U;
        output.push_back(std::move(frame));
        drain_contiguous(state, output);
        return output;
    }

    ReorderedFrame frame;
    frame.session = input.session;
    frame.sequence_number = input.sequence_number;
    frame.timestamp_ns = input.timestamp_ns;
    frame.payload = std::move(input.payload);
    state.buffered.emplace(input.sequence_number, std::move(frame));
    state.counters.reordered_packets += 1U;

    while (state.buffered.size() > config_.max_buffered_frames) {
        force_oldest(state, output);
    }
    return output;
}

bool ReorderEngine::oldest_buffered(
    const SessionState& state, std::uint32_t& sequence_number) const {
    bool found = false;
    std::uint32_t smallest_distance = std::numeric_limits<std::uint32_t>::max();
    for (const auto& entry : state.buffered) {
        const std::uint32_t distance = entry.first - state.next_expected;
        if (distance < kHalfSequenceSpace && distance < smallest_distance) {
            found = true;
            smallest_distance = distance;
            sequence_number = entry.first;
        }
    }
    return found;
}

void ReorderEngine::force_oldest(
    SessionState& state, std::vector<ReorderedFrame>& output) {
    std::uint32_t sequence_number = 0;
    if (!oldest_buffered(state, sequence_number)) {
        return;
    }

    const std::uint32_t gap = sequence_number - state.next_expected;
    if (gap != 0U) {
        state.counters.lost_packets += static_cast<std::uint64_t>(gap);
        state.counters.gap_events += 1U;
    }
    state.next_expected = sequence_number;
    emit_buffered_sequence(state, sequence_number, output);
    drain_contiguous(state, output);
}

void ReorderEngine::emit_buffered_sequence(
    SessionState& state, std::uint32_t sequence_number,
    std::vector<ReorderedFrame>& output) {
    const auto iterator = state.buffered.find(sequence_number);
    if (iterator == state.buffered.end()) {
        return;
    }
    ReorderedFrame frame = std::move(iterator->second);
    state.buffered.erase(iterator);
    state.next_expected = sequence_number + 1U;
    state.counters.delivered_packets += 1U;
    output.push_back(std::move(frame));
}

void ReorderEngine::drain_contiguous(
    SessionState& state, std::vector<ReorderedFrame>& output) {
    while (true) {
        const auto iterator = state.buffered.find(state.next_expected);
        if (iterator == state.buffered.end()) {
            return;
        }
        const std::uint32_t sequence_number = state.next_expected;
        emit_buffered_sequence(state, sequence_number, output);
    }
}

std::vector<ReorderedFrame> ReorderEngine::flush() {
    std::vector<ReorderedFrame> output;
    for (auto& entry : sessions_) {
        std::vector<ReorderedFrame> session_frames = flush_one(entry.second);
        output.insert(output.end(),
                      std::make_move_iterator(session_frames.begin()),
                      std::make_move_iterator(session_frames.end()));
    }
    return output;
}

std::vector<ReorderedFrame> ReorderEngine::flush(
    const SessionKey& session) {
    const auto iterator = sessions_.find(session);
    if (iterator == sessions_.end()) {
        return {};
    }
    return flush_one(iterator->second);
}

std::vector<ReorderedFrame> ReorderEngine::flush_one(SessionState& state) {
    std::vector<ReorderedFrame> output;
    if (!state.initialized) {
        return output;
    }
    while (!state.buffered.empty()) {
        force_oldest(state, output);
    }
    return output;
}

void ReorderEngine::reset() noexcept {
    sessions_.clear();
}

ReorderStats ReorderEngine::stats() const {
    ReorderStats result;
    result.tracked_sessions = sessions_.size();
    for (const auto& entry : sessions_) {
        const SessionState& state = entry.second;
        result.received_packets += state.counters.received_packets;
        result.delivered_packets += state.counters.delivered_packets;
        result.duplicate_packets += state.counters.duplicate_packets;
        result.lost_packets += state.counters.lost_packets;
        result.gap_events += state.counters.gap_events;
        result.reordered_packets += state.counters.reordered_packets;
        result.buffered_packets += state.buffered.size();
    }
    return result;
}

std::optional<ReorderStats> ReorderEngine::stats(
    const SessionKey& session) const {
    const auto iterator = sessions_.find(session);
    if (iterator == sessions_.end()) {
        return std::nullopt;
    }
    ReorderStats result = iterator->second.counters;
    result.buffered_packets = iterator->second.buffered.size();
    result.tracked_sessions = 1U;
    return result;
}

}  // namespace erspan
