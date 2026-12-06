#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <stdexcept>
#include <string>
#include <variant>
#include <vector>

namespace rtcp_xr {

inline constexpr uint8_t kRtcpXrPacketType = 207;
inline constexpr uint8_t kRtcpVersion = 2;

enum class BlockType : uint8_t {
    LossRle = 1,
    DuplicateRle = 2,
    PacketReceiptTimes = 3,
    StatisticsSummary = 6,
    VoipMetrics = 7,
};

enum class PacketStatus : uint8_t {
    Received = 0,
    Lost = 1,
    Discarded = 2,
};

enum class TtlOrHopLimit : uint8_t {
    None = 0,
    Ipv4Ttl = 1,
    Ipv6HopLimit = 2,
};

class XrError : public std::runtime_error {
public:
    explicit XrError(const std::string& message) : std::runtime_error(message) {}
};

/**
 * One RFC 3611 Loss/Duplicate RLE report block.
 *
 * `received` contains one Boolean for each packet actually covered by the
 * report after thinning.  true means that the packet was received, false
 * means it was lost.
 * `end_seq` is exclusive and is interpreted modulo 65536.
 *
 * For Duplicate RLE the same field carries the duplicate trace: true means
 * that the packet was duplicated and false means that it was not.
 */
struct RleReportBlock {
    uint32_t ssrc = 0;
    uint16_t begin_seq = 0;
    uint16_t end_seq = 0;
    uint8_t thinning = 0;
    std::vector<bool> received;
};

struct LossRleReportBlock : RleReportBlock {};
struct DuplicateRleReportBlock : RleReportBlock {};

struct PacketReceiptTimesReportBlock {
    uint32_t ssrc = 0;
    uint16_t begin_seq = 0;
    uint16_t end_seq = 0;
    uint8_t thinning = 0;
    std::vector<uint32_t> receipt_times;
};

struct StatisticsSummaryReportBlock {
    uint32_t ssrc = 0;
    uint16_t begin_seq = 0;
    uint16_t end_seq = 0;

    bool loss_reports = false;
    bool duplicate_reports = false;
    bool jitter_reports = false;
    TtlOrHopLimit ttl_or_hop_limit = TtlOrHopLimit::None;

    uint32_t lost_packets = 0;
    uint32_t dup_packets = 0;
    uint32_t min_jitter = 0;
    uint32_t max_jitter = 0;
    uint32_t mean_jitter = 0;
    uint32_t dev_jitter = 0;
    uint8_t min_ttl_or_hl = 0;
    uint8_t max_ttl_or_hl = 0;
    uint8_t mean_ttl_or_hl = 0;
    uint8_t dev_ttl_or_hl = 0;
};

struct VoipMetricsReportBlock {
    uint32_t ssrc = 0;

    uint8_t loss_rate = 0;
    uint8_t discard_rate = 0;
    uint8_t burst_density = 0;
    uint8_t gap_density = 0;
    uint16_t burst_duration = 0;
    uint16_t gap_duration = 0;
    uint16_t round_trip_delay = 0;
    uint16_t end_system_delay = 0;
    int8_t signal_level = 0;
    int8_t noise_level = 0;
    uint8_t rerl = 0;
    uint8_t gmin = 16;
    uint8_t r_factor = 0;
    uint8_t ext_r_factor = 0;
    uint8_t mos_lq = 0;
    uint8_t mos_cq = 0;
    uint8_t rx_config = 0;
    uint8_t reserved = 0;
    uint16_t jb_nominal = 0;
    uint16_t jb_maximum = 0;
    uint16_t jb_abs_max = 0;
};

struct UnknownReportBlock {
    uint8_t block_type = 0;
    uint8_t type_specific = 0;
    std::vector<uint8_t> payload;
};

using ReportBlock = std::variant<LossRleReportBlock,
                                 DuplicateRleReportBlock,
                                 PacketReceiptTimesReportBlock,
                                 StatisticsSummaryReportBlock,
                                 VoipMetricsReportBlock,
                                 UnknownReportBlock>;

struct RtcpXrPacket {
    uint32_t sender_ssrc = 0;
    std::vector<ReportBlock> blocks;
};

using LossRleBlock = LossRleReportBlock;
using DuplicateRleBlock = DuplicateRleReportBlock;
using PacketReceiptTimesBlock = PacketReceiptTimesReportBlock;
using StatisticsSummaryBlock = StatisticsSummaryReportBlock;
using VoipMetricsBlock = VoipMetricsReportBlock;
using LossRLEBlock = LossRleReportBlock;
using DuplicateRLEBlock = DuplicateRleReportBlock;
using XrPacket = RtcpXrPacket;
using RtcpXrCompoundPacket = RtcpXrPacket;
using PacketEventStatus = PacketStatus;

/**
 * Number of reported packets in [begin_seq, end_seq), modulo 65536, after
 * RFC 3611 thinning.  A zero-length interval is represented by begin == end.
 */
uint32_t reported_packet_count(uint16_t begin_seq,
                               uint16_t end_seq,
                               uint8_t thinning);

/**
 * Optimal RFC 3611 RLE encoding.  The returned words are host-order 16-bit
 * words and include the terminating null chunk (and, when required for
 * 32-bit alignment, one additional padding null chunk).
 */
std::vector<uint16_t> encode_rle_chunks(const std::vector<bool>& received);
std::vector<uint16_t> encode_rle_optimal(const std::vector<bool>& received);
std::vector<uint16_t> encode_rle(const std::vector<bool>& received);
std::vector<uint16_t> encode_loss_rle(const std::vector<bool>& received);
std::vector<uint16_t> encode_duplicate_rle(const std::vector<bool>& received);

/**
 * Decode an RFC 3611 RLE chunk list.  `expected_packets` is the number of
 * status bits in the report interval.  Extra bits in a final bit-vector
 * chunk must be zero.
 */
bool decode_rle_chunks(const std::vector<uint16_t>& chunks,
                       std::size_t expected_packets,
                       std::vector<bool>& received,
                       std::string* error = nullptr);
bool decode_rle(const std::vector<uint16_t>& chunks,
                std::size_t expected_packets,
                std::vector<bool>& received,
                std::string* error = nullptr);
bool decode_loss_rle(const std::vector<uint16_t>& chunks,
                     std::size_t expected_packets,
                     std::vector<bool>& received,
                     std::string* error = nullptr);
bool decode_duplicate_rle(const std::vector<uint16_t>& chunks,
                          std::size_t expected_packets,
                          std::vector<bool>& received,
                          std::string* error = nullptr);

std::optional<LossRleReportBlock> make_loss_rle_block(
    uint32_t ssrc,
    uint16_t begin_seq,
    const std::vector<bool>& received,
    uint8_t thinning = 0,
    std::string* error = nullptr);
std::optional<DuplicateRleReportBlock> make_duplicate_rle_block(
    uint32_t ssrc,
    uint16_t begin_seq,
    const std::vector<bool>& received,
    uint8_t thinning = 0,
    std::string* error = nullptr);
std::optional<LossRleReportBlock> build_loss_rle_block(
    uint32_t ssrc,
    uint16_t begin_seq,
    const std::vector<bool>& received,
    uint8_t thinning = 0,
    std::string* error = nullptr);
std::optional<DuplicateRleReportBlock> build_duplicate_rle_block(
    uint32_t ssrc,
    uint16_t begin_seq,
    const std::vector<bool>& received,
    uint8_t thinning = 0,
    std::string* error = nullptr);

/**
 * Burst/gap metrics as encoded in RFC 3611 section 4.7.  Rates and densities
 * are fixed-point values with the binary point at the left edge (0..255).
 * Durations are mean values in milliseconds, rounded to the nearest integer.
 */
struct BurstGapMetrics {
    uint32_t packets_expected = 0;
    uint32_t packets_received = 0;
    uint32_t packets_lost = 0;
    uint32_t packets_discarded = 0;

    uint32_t burst_packets = 0;
    uint32_t gap_packets = 0;
    uint32_t packets_lost_in_bursts = 0;
    uint32_t packets_discarded_in_bursts = 0;
    uint32_t packets_lost_in_gaps = 0;
    uint32_t packets_discarded_in_gaps = 0;
    uint32_t burst_count = 0;
    uint32_t gap_count = 0;

    uint8_t loss_rate = 0;
    uint8_t discard_rate = 0;
    uint8_t burst_density = 0;
    uint8_t gap_density = 0;
    uint16_t burst_duration = 0;
    uint16_t gap_duration = 0;
};

/**
 * Streaming Gmin burst/gap analyzer.
 *
 * A burst starts and ends with a lost/discarded packet and is not split by
 * fewer than `gmin_packets` consecutive received packets.  The default of 16
 * is the RFC 3611 recommendation.
 */
class GminBurstGapAnalyzer {
public:
    explicit GminBurstGapAnalyzer(uint8_t gmin_packets = 16,
                                  double packet_spacing_ms = 20.0);

    void begin_window(double start_time_ms = 0.0);
    void on_packet(PacketStatus status, double timestamp_ms);
    void on_packet(PacketStatus status);
    void on_packet(bool received, double timestamp_ms);
    void on_packet(bool received);
    void record_packet(PacketStatus status, double timestamp_ms) {
        on_packet(status, timestamp_ms);
    }
    void record_packet(PacketStatus status) { on_packet(status); }
    void clear();

    BurstGapMetrics metrics() const;
    BurstGapMetrics metrics(double report_end_ms) const;
    BurstGapMetrics finish_window(double report_end_ms);

    uint8_t gmin_packets() const noexcept { return gmin_packets_; }
    double packet_spacing_ms() const noexcept { return packet_spacing_ms_; }
    void set_gmin_packets(uint8_t value) noexcept { gmin_packets_ = value; }
    void set_packet_spacing_ms(double value);

    void fill_voip_metrics(VoipMetricsReportBlock& block) const;

private:
    struct Event {
        PacketStatus status;
        double timestamp_ms;
    };

    uint8_t gmin_packets_;
    double packet_spacing_ms_;
    double window_start_ms_;
    double next_timestamp_ms_;
    bool window_started_;
    std::vector<Event> events_;
};

using BurstGapAnalyzer = GminBurstGapAnalyzer;

BurstGapMetrics analyze_burst_gap(const std::vector<PacketStatus>& statuses,
                                  uint8_t gmin_packets = 16,
                                  double packet_spacing_ms = 20.0,
                                  double window_start_ms = 0.0,
                                  double report_end_ms = -1.0);
BurstGapMetrics analyze_burst_gap(const std::vector<bool>& received,
                                  uint8_t gmin_packets = 16,
                                  double packet_spacing_ms = 20.0,
                                  double window_start_ms = 0.0,
                                  double report_end_ms = -1.0);

bool serialize_block(const ReportBlock& block,
                     std::vector<uint8_t>& out,
                     std::string* error = nullptr);
std::vector<uint8_t> serialize_block(const ReportBlock& block);
std::vector<uint8_t> serialize(const ReportBlock& block);

bool serialize_packet(const RtcpXrPacket& packet,
                      std::vector<uint8_t>& out,
                      std::string* error = nullptr);
std::vector<uint8_t> serialize_packet(const RtcpXrPacket& packet);
std::vector<uint8_t> serialize(const RtcpXrPacket& packet);
std::vector<uint8_t> encode(const RtcpXrPacket& packet);
std::vector<uint8_t> encode(const ReportBlock& block);

bool parse_block(const uint8_t* data,
                 std::size_t size,
                 ReportBlock& out,
                 std::string* error = nullptr);
std::optional<ReportBlock> parse_block(const uint8_t* data, std::size_t size);
bool parse_block(const std::vector<uint8_t>& data,
                 ReportBlock& out,
                 std::string* error = nullptr);
std::optional<ReportBlock> parse_block(const std::vector<uint8_t>& data);

bool parse_packet(const uint8_t* data,
                  std::size_t size,
                  RtcpXrPacket& out,
                  std::string* error = nullptr);
std::optional<RtcpXrPacket> parse_packet(const uint8_t* data, std::size_t size);
std::optional<RtcpXrPacket> parse(const uint8_t* data, std::size_t size);
std::optional<RtcpXrPacket> decode(const uint8_t* data, std::size_t size);
std::optional<RtcpXrPacket> deserialize(const uint8_t* data, std::size_t size);

bool parse_packet(const std::vector<uint8_t>& data,
                  RtcpXrPacket& out,
                  std::string* error = nullptr);
std::optional<RtcpXrPacket> parse_packet(const std::vector<uint8_t>& data);
std::optional<RtcpXrPacket> parse(const std::vector<uint8_t>& data);
std::optional<RtcpXrPacket> decode(const std::vector<uint8_t>& data);
std::optional<RtcpXrPacket> deserialize(const std::vector<uint8_t>& data);

}  // namespace rtcp_xr

namespace rtcpxr = rtcp_xr;
