#ifndef ERSPAN_ERSPAN_HPP
#define ERSPAN_ERSPAN_HPP

#include <array>
#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace erspan {

inline constexpr std::uint16_t kGreProtocolTypeII = 0x88BEU;
inline constexpr std::uint16_t kGreProtocolTypeIII = 0x22EBU;

using Bytes = std::vector<std::uint8_t>;
using TimestampNs = std::uint64_t;

struct GreHeader {
    std::uint16_t protocol_type = 0;
    bool checksum_present = false;
    bool key_present = false;
    bool sequence_present = false;
    std::uint16_t checksum = 0;
    std::uint16_t reserved1 = 0;
    std::uint32_t key = 0;
    std::uint32_t sequence_number = 0;
};

struct TypeIIHeader {
    std::uint8_t version = 1;
    std::uint16_t vlan = 0;
    std::uint8_t cos = 0;
    std::uint8_t encap = 0;
    bool truncated = false;
    std::uint16_t session_id = 0;
    std::uint32_t index = 0;
    std::uint16_t reserved = 0;
};

enum class BsoIntegrity : std::uint8_t {
    Complete = 0,
    Short = 1,
    Oversized = 2,
    Incomplete = 3,
};

enum class TimestampGranularity : std::uint8_t {
    HundredMicroseconds = 0,
    HundredNanoseconds = 1,
    Ieee1588 = 2,
    Nanoseconds = 3,
};

enum class Direction : std::uint8_t {
    Ingress = 0,
    Egress = 1,
};

struct TypeIIIHeader {
    std::uint8_t version = 2;
    std::uint16_t vlan = 0;
    std::uint8_t cos = 0;
    BsoIntegrity bso = BsoIntegrity::Complete;
    bool truncated = false;
    std::uint16_t session_id = 0;
    std::uint32_t timestamp = 0;
    std::uint16_t sgt = 0;
    bool p = false;
    std::uint8_t ft = 0;
    std::uint8_t hw_id = 0;
    Direction direction = Direction::Ingress;
    TimestampGranularity gra = TimestampGranularity::HundredMicroseconds;
    bool o = false;

    [[nodiscard]] bool platform_subheader_present() const noexcept { return o; }
};

struct PlatformSubheader {
    std::uint8_t platform_id = 0;
    std::uint32_t timestamp_upper = 0;
    std::uint32_t platform_specific = 0;

    [[nodiscard]] std::uint64_t to_raw() const noexcept;
    [[nodiscard]] static PlatformSubheader from_raw(std::uint64_t raw) noexcept;
};

struct Packet {
    GreHeader gre;
    std::optional<TypeIIHeader> type_ii;
    std::optional<TypeIIIHeader> type_iii;
    std::optional<PlatformSubheader> platform;
    Bytes payload;
};

enum class DecodeError : std::uint8_t {
    None = 0,
    Truncated,
    UnsupportedProtocol,
    UnsupportedGreVersion,
    UnsupportedGreRouting,
    NonZeroGreReserved,
    BadGreChecksum,
    InvalidTypeIIVersion,
    InvalidTypeIIIVersion,
    MissingPlatformSubheader,
    UnexpectedPlatformSubheader,
    InvalidField,
};

struct DecodeResult {
    std::optional<Packet> packet;
    DecodeError error = DecodeError::None;
    std::string message;

    [[nodiscard]] bool ok() const noexcept { return packet.has_value(); }
    explicit operator bool() const noexcept { return ok(); }
};

[[nodiscard]] std::uint16_t internet_checksum(const std::uint8_t* data,
                                              std::size_t size) noexcept;

[[nodiscard]] Bytes encode(const Packet& packet);

[[nodiscard]] DecodeResult decode(const std::uint8_t* data, std::size_t size,
                                  bool verify_checksum = true);
[[nodiscard]] DecodeResult decode(const Bytes& bytes,
                                  bool verify_checksum = true);

class TimestampNormalizer {
public:
    [[nodiscard]] std::optional<TimestampNs> normalize(
        std::uint32_t raw,
        TimestampGranularity granularity);
    [[nodiscard]] std::optional<TimestampNs> normalize(
        const TypeIIIHeader& header,
        const PlatformSubheader* platform = nullptr);
    void reset() noexcept;

private:
    bool initialized_ = false;
    TimestampGranularity granularity_ =
        TimestampGranularity::HundredMicroseconds;
    std::uint32_t last_raw_ = 0;
    std::uint64_t unwrapped_raw_ = 0;
};

[[nodiscard]] TimestampNs ieee1588_to_ns(std::uint32_t seconds,
                                         std::uint32_t nanoseconds) noexcept;

struct IpAddress {
    std::array<std::uint8_t, 16> bytes{};
    std::uint8_t length = 4;

    IpAddress() = default;
    explicit IpAddress(std::uint32_t ipv4_host_order) noexcept;

    [[nodiscard]] static IpAddress ipv4(
        std::uint32_t ipv4_host_order) noexcept;
    [[nodiscard]] static IpAddress ipv4(
        const std::array<std::uint8_t, 4>& address) noexcept;
    [[nodiscard]] static IpAddress ipv6(
        const std::array<std::uint8_t, 16>& address) noexcept;
    [[nodiscard]] std::string to_string() const;

    [[nodiscard]] bool operator==(const IpAddress& other) const noexcept;
    [[nodiscard]] bool operator!=(const IpAddress& other) const noexcept;
    [[nodiscard]] bool operator<(const IpAddress& other) const noexcept;
};

struct SessionKey {
    IpAddress source_ip;
    std::uint16_t session_id = 0;

    [[nodiscard]] bool operator==(const SessionKey& other) const noexcept;
    [[nodiscard]] bool operator!=(const SessionKey& other) const noexcept;
    [[nodiscard]] bool operator<(const SessionKey& other) const noexcept;
};

struct ReorderedFrame {
    SessionKey session;
    std::uint32_t sequence_number = 0;
    std::optional<TimestampNs> timestamp_ns;
    Bytes payload;
};

struct ReorderInput {
    SessionKey session;
    std::uint32_t sequence_number = 0;
    std::optional<TimestampNs> timestamp_ns;
    Bytes payload;
};

struct ReorderConfig {
    std::size_t max_buffered_frames = 64;
    std::uint32_t max_sequence_distance = 4096;
};

struct ReorderStats {
    std::uint64_t received_packets = 0;
    std::uint64_t delivered_packets = 0;
    std::uint64_t duplicate_packets = 0;
    std::uint64_t lost_packets = 0;
    std::uint64_t gap_events = 0;
    std::uint64_t reordered_packets = 0;
    std::size_t buffered_packets = 0;
    std::size_t tracked_sessions = 0;
};

class ReorderEngine {
public:
    explicit ReorderEngine(ReorderConfig config = {});

    [[nodiscard]] std::vector<ReorderedFrame> push(ReorderInput input);
    [[nodiscard]] std::vector<ReorderedFrame> push(
        IpAddress source_ip, std::uint16_t session_id,
        std::uint32_t sequence_number, Bytes payload,
        std::optional<TimestampNs> timestamp_ns = std::nullopt);
    [[nodiscard]] std::vector<ReorderedFrame> push(
        const Packet& packet, IpAddress source_ip,
        std::optional<TimestampNs> timestamp_ns = std::nullopt);

    [[nodiscard]] std::vector<ReorderedFrame> flush();
    [[nodiscard]] std::vector<ReorderedFrame> flush(const SessionKey& session);

    void reset() noexcept;

    [[nodiscard]] ReorderStats stats() const;
    [[nodiscard]] std::optional<ReorderStats> stats(
        const SessionKey& session) const;

private:
    struct SessionState {
        bool initialized = false;
        std::uint32_t next_expected = 0;
        std::unordered_map<std::uint32_t, ReorderedFrame> buffered;
        ReorderStats counters;
    };

    ReorderConfig config_;
    std::map<SessionKey, SessionState> sessions_;

    [[nodiscard]] std::vector<ReorderedFrame> push_impl(
        SessionState& state, ReorderInput input);
    void emit_buffered_sequence(SessionState& state,
                                std::uint32_t sequence_number,
                                std::vector<ReorderedFrame>& output);
    void drain_contiguous(SessionState& state,
                          std::vector<ReorderedFrame>& output);
    [[nodiscard]] bool oldest_buffered(
        const SessionState& state, std::uint32_t& sequence_number) const;
    void force_oldest(SessionState& state,
                      std::vector<ReorderedFrame>& output);
    [[nodiscard]] std::vector<ReorderedFrame> flush_one(
        SessionState& state);
};

}  // namespace erspan

#endif
