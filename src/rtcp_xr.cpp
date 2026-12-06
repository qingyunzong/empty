#include "rtcp_xr/rtcp_xr.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <utility>
#include <type_traits>

namespace rtcp_xr {
namespace {

constexpr uint32_t kMaxPointerCount = std::numeric_limits<uint32_t>::max();
constexpr uint16_t kRunMaxLength = 16383;
constexpr uint16_t kBitVectorBits = 15;

bool set_error(std::string* error, const std::string& message) {
    if (error != nullptr) {
        *error = message;
    }
    return false;
}

uint16_t read_u16(const uint8_t* data) {
    return static_cast<uint16_t>((static_cast<uint16_t>(data[0]) << 8U) |
                                 static_cast<uint16_t>(data[1]));
}

uint32_t read_u32(const uint8_t* data) {
    return (static_cast<uint32_t>(data[0]) << 24U) |
           (static_cast<uint32_t>(data[1]) << 16U) |
           (static_cast<uint32_t>(data[2]) << 8U) |
           static_cast<uint32_t>(data[3]);
}

void append_u16(std::vector<uint8_t>& out, uint16_t value) {
    out.push_back(static_cast<uint8_t>((value >> 8U) & 0xFFU));
    out.push_back(static_cast<uint8_t>(value & 0xFFU));
}

void append_u32(std::vector<uint8_t>& out, uint32_t value) {
    out.push_back(static_cast<uint8_t>((value >> 24U) & 0xFFU));
    out.push_back(static_cast<uint8_t>((value >> 16U) & 0xFFU));
    out.push_back(static_cast<uint8_t>((value >> 8U) & 0xFFU));
    out.push_back(static_cast<uint8_t>(value & 0xFFU));
}

uint8_t fixed_fraction(uint32_t numerator, uint32_t denominator) {
    if (denominator == 0) {
        return 0;
    }
    const uint64_t scaled =
        (static_cast<uint64_t>(numerator) * 256U) / denominator;
    if (scaled > 255U) {
        return 255U;
    }
    return static_cast<uint8_t>(scaled);
}

uint16_t mean_duration(uint64_t total_ms, uint32_t count) {
    if (count == 0) {
        return 0;
    }
    const double mean =
        static_cast<double>(total_ms) / static_cast<double>(count);
    const double rounded = std::round(mean);
    if (rounded <= 0.0) {
        return 0;
    }
    if (rounded >= 65535.0) {
        return 65535;
    }
    return static_cast<uint16_t>(rounded);
}

bool serialize_rle(const RleReportBlock& block,
                   BlockType type,
                   std::vector<uint8_t>& out,
                   std::string* error) {
    if (block.thinning > 15U) {
        return set_error(error, "RLE thinning must be in the range 0..15");
    }
    const uint32_t expected =
        reported_packet_count(block.begin_seq, block.end_seq, block.thinning);
    if (expected != block.received.size()) {
        return set_error(error,
                         "RLE status count does not match the sequence interval");
    }

    const std::vector<uint16_t> chunks = encode_rle_chunks(block.received);
    const size_t chunk_words = chunks.size();
    if (chunk_words == 0 || chunk_words > 65534U) {
        return set_error(error, "RLE chunk list is too large");
    }
    const size_t total_words = 3U + chunk_words / 2U;
    if (total_words > 65536U) {
        return set_error(error, "RLE block is too large");
    }

    out.clear();
    out.reserve(total_words * 4U);
    append_u16(out, static_cast<uint16_t>(
                        (static_cast<uint16_t>(type) << 8U) |
                        static_cast<uint16_t>(block.thinning)));
    append_u16(out, static_cast<uint16_t>(total_words - 1U));
    append_u32(out, block.ssrc);
    append_u16(out, block.begin_seq);
    append_u16(out, block.end_seq);
    for (const uint16_t word : chunks) {
        append_u16(out, word);
    }
    return true;
}

bool parse_rle(const uint8_t* data,
               size_t size,
               BlockType type,
               ReportBlock& out,
               std::string* error) {
    if (size < 16U) {
        return set_error(error, "RLE block is shorter than its fixed fields");
    }
    const uint8_t block_type = data[0];
    const uint8_t type_specific = data[1];
    if (block_type != static_cast<uint8_t>(type)) {
        return set_error(error, "RLE block type mismatch");
    }
    const uint8_t thinning = static_cast<uint8_t>(type_specific & 0x0FU);
    if (thinning > 15U) {
        return set_error(error, "invalid RLE thinning");
    }

    RleReportBlock block;
    block.ssrc = read_u32(data + 4U);
    block.begin_seq = read_u16(data + 8U);
    block.end_seq = read_u16(data + 10U);
    block.thinning = thinning;

    const uint32_t expected =
        reported_packet_count(block.begin_seq, block.end_seq, thinning);
    std::vector<uint16_t> chunks;
    chunks.reserve((size - 12U) / 2U);
    for (size_t offset = 12U; offset < size; offset += 2U) {
        chunks.push_back(read_u16(data + offset));
    }
    if (!decode_rle_chunks(chunks, expected, block.received, error)) {
        return false;
    }

    if (type == BlockType::LossRle) {
        LossRleReportBlock value;
        static_cast<RleReportBlock&>(value) = block;
        out = value;
    } else {
        DuplicateRleReportBlock value;
        static_cast<RleReportBlock&>(value) = block;
        out = value;
    }
    return true;
}

bool serialize_unknown(const UnknownReportBlock& block,
                       std::vector<uint8_t>& out,
                       std::string* error) {
    if (block.payload.size() % 4U != 0U) {
        return set_error(error,
                         "unknown report block payload must be a multiple of 4");
    }
    const size_t total_bytes = 4U + block.payload.size();
    if (total_bytes / 4U > 65536U) {
        return set_error(error, "unknown report block is too large");
    }
    out.clear();
    out.reserve(total_bytes);
    out.push_back(block.block_type);
    out.push_back(block.type_specific);
    append_u16(out, static_cast<uint16_t>(total_bytes / 4U - 1U));
    out.insert(out.end(), block.payload.begin(), block.payload.end());
    return true;
}

bool serialize_receipt_times(const PacketReceiptTimesReportBlock& block,
                             std::vector<uint8_t>& out,
                             std::string* error) {
    if (block.thinning > 15U) {
        return set_error(error,
                         "receipt-times thinning must be in the range 0..15");
    }
    const uint32_t expected =
        reported_packet_count(block.begin_seq, block.end_seq, block.thinning);
    if (expected != block.receipt_times.size()) {
        return set_error(
            error,
            "receipt-time count does not match the sequence interval");
    }
    const size_t total_words = 3U + block.receipt_times.size();
    if (total_words > 65536U) {
        return set_error(error, "receipt-times block is too large");
    }

    out.clear();
    out.reserve(total_words * 4U);
    append_u16(out,
               static_cast<uint16_t>(
                   (static_cast<uint16_t>(BlockType::PacketReceiptTimes)
                    << 8U) |
                   static_cast<uint16_t>(block.thinning)));
    append_u16(out, static_cast<uint16_t>(total_words - 1U));
    append_u32(out, block.ssrc);
    append_u16(out, block.begin_seq);
    append_u16(out, block.end_seq);
    for (const uint32_t receipt_time : block.receipt_times) {
        append_u32(out, receipt_time);
    }
    return true;
}

bool parse_receipt_times(const uint8_t* data,
                         size_t size,
                         ReportBlock& out,
                         std::string* error) {
    if (size < 12U) {
        return set_error(error,
                         "receipt-times block is shorter than its fixed fields");
    }
    const uint8_t thinning = static_cast<uint8_t>(data[1] & 0x0FU);
    if (thinning > 15U) {
        return set_error(error, "invalid receipt-times thinning");
    }
    PacketReceiptTimesReportBlock block;
    block.ssrc = read_u32(data + 4U);
    block.begin_seq = read_u16(data + 8U);
    block.end_seq = read_u16(data + 10U);
    block.thinning = thinning;

    const uint32_t expected =
        reported_packet_count(block.begin_seq, block.end_seq, thinning);
    const size_t count = (size - 12U) / 4U;
    if (count != expected) {
        return set_error(
            error,
            "receipt-time count does not match the sequence interval");
    }
    block.receipt_times.reserve(count);
    for (size_t offset = 12U; offset < size; offset += 4U) {
        block.receipt_times.push_back(read_u32(data + offset));
    }
    out = std::move(block);
    return true;
}

bool serialize_statistics_summary(
    const StatisticsSummaryReportBlock& block,
    std::vector<uint8_t>& out,
    std::string* error) {
    const bool to_h_valid =
        block.ttl_or_hop_limit == TtlOrHopLimit::None ||
        block.ttl_or_hop_limit == TtlOrHopLimit::Ipv4Ttl ||
        block.ttl_or_hop_limit == TtlOrHopLimit::Ipv6HopLimit;
    if (!to_h_valid) {
        return set_error(error, "invalid TTL or Hop Limit flag");
    }

    uint8_t flags = 0;
    if (block.loss_reports) {
        flags = static_cast<uint8_t>(flags | 0x80U);
    }
    if (block.duplicate_reports) {
        flags = static_cast<uint8_t>(flags | 0x40U);
    }
    if (block.jitter_reports) {
        flags = static_cast<uint8_t>(flags | 0x20U);
    }
    flags = static_cast<uint8_t>(
        flags | (static_cast<uint8_t>(block.ttl_or_hop_limit) << 3U));

    constexpr size_t kTotalWords = 10U;
    out.clear();
    out.reserve(kTotalWords * 4U);
    append_u16(out, static_cast<uint16_t>(
                        (static_cast<uint16_t>(BlockType::StatisticsSummary)
                         << 8U) |
                        static_cast<uint16_t>(flags)));
    append_u16(out, static_cast<uint16_t>(kTotalWords - 1U));
    append_u32(out, block.ssrc);
    append_u16(out, block.begin_seq);
    append_u16(out, block.end_seq);
    append_u32(out, block.lost_packets);
    append_u32(out, block.dup_packets);
    append_u32(out, block.min_jitter);
    append_u32(out, block.max_jitter);
    append_u32(out, block.mean_jitter);
    append_u32(out, block.dev_jitter);
    out.push_back(block.min_ttl_or_hl);
    out.push_back(block.max_ttl_or_hl);
    out.push_back(block.mean_ttl_or_hl);
    out.push_back(block.dev_ttl_or_hl);
    return true;
}

bool parse_statistics_summary(const uint8_t* data,
                              size_t size,
                              ReportBlock& out,
                              std::string* error) {
    if (size != 40U) {
        return set_error(error,
                         "statistics-summary block must be 40 bytes long");
    }
    const uint8_t flags = data[1];
    const uint8_t to_h = static_cast<uint8_t>((flags >> 3U) & 0x03U);
    if (to_h > static_cast<uint8_t>(TtlOrHopLimit::Ipv6HopLimit)) {
        return set_error(error, "invalid TTL or Hop Limit flag");
    }

    StatisticsSummaryReportBlock block;
    block.ssrc = read_u32(data + 4U);
    block.begin_seq = read_u16(data + 8U);
    block.end_seq = read_u16(data + 10U);
    block.loss_reports = (flags & 0x80U) != 0U;
    block.duplicate_reports = (flags & 0x40U) != 0U;
    block.jitter_reports = (flags & 0x20U) != 0U;
    block.ttl_or_hop_limit = static_cast<TtlOrHopLimit>(to_h);
    block.lost_packets = read_u32(data + 12U);
    block.dup_packets = read_u32(data + 16U);
    block.min_jitter = read_u32(data + 20U);
    block.max_jitter = read_u32(data + 24U);
    block.mean_jitter = read_u32(data + 28U);
    block.dev_jitter = read_u32(data + 32U);
    block.min_ttl_or_hl = data[36U];
    block.max_ttl_or_hl = data[37U];
    block.mean_ttl_or_hl = data[38U];
    block.dev_ttl_or_hl = data[39U];
    out = block;
    return true;
}

bool serialize_voip_metrics(const VoipMetricsReportBlock& block,
                            std::vector<uint8_t>& out,
                            std::string* error) {
    if (block.reserved != 0U) {
        return set_error(error, "VoIP metrics reserved byte must be zero");
    }
    constexpr size_t kTotalWords = 9U;
    out.clear();
    out.reserve(kTotalWords * 4U);
    append_u16(out, static_cast<uint16_t>(
                        static_cast<uint16_t>(BlockType::VoipMetrics) << 8U));
    append_u16(out, static_cast<uint16_t>(kTotalWords - 1U));
    append_u32(out, block.ssrc);
    out.push_back(block.loss_rate);
    out.push_back(block.discard_rate);
    out.push_back(block.burst_density);
    out.push_back(block.gap_density);
    append_u16(out, block.burst_duration);
    append_u16(out, block.gap_duration);
    append_u16(out, block.round_trip_delay);
    append_u16(out, block.end_system_delay);
    out.push_back(static_cast<uint8_t>(block.signal_level));
    out.push_back(static_cast<uint8_t>(block.noise_level));
    out.push_back(block.rerl);
    out.push_back(block.gmin);
    out.push_back(block.r_factor);
    out.push_back(block.ext_r_factor);
    out.push_back(block.mos_lq);
    out.push_back(block.mos_cq);
    out.push_back(block.rx_config);
    out.push_back(block.reserved);
    append_u16(out, block.jb_nominal);
    append_u16(out, block.jb_maximum);
    append_u16(out, block.jb_abs_max);
    return true;
}

bool parse_voip_metrics(const uint8_t* data,
                        size_t size,
                        ReportBlock& out,
                        std::string* error) {
    if (size != 36U) {
        return set_error(error, "VoIP metrics block must be 36 bytes long");
    }
    VoipMetricsReportBlock block;
    block.ssrc = read_u32(data + 4U);
    block.loss_rate = data[8U];
    block.discard_rate = data[9U];
    block.burst_density = data[10U];
    block.gap_density = data[11U];
    block.burst_duration = read_u16(data + 12U);
    block.gap_duration = read_u16(data + 14U);
    block.round_trip_delay = read_u16(data + 16U);
    block.end_system_delay = read_u16(data + 18U);
    block.signal_level = static_cast<int8_t>(data[20U]);
    block.noise_level = static_cast<int8_t>(data[21U]);
    block.rerl = data[22U];
    block.gmin = data[23U];
    block.r_factor = data[24U];
    block.ext_r_factor = data[25U];
    block.mos_lq = data[26U];
    block.mos_cq = data[27U];
    block.rx_config = data[28U];
    block.reserved = data[29U];
    block.jb_nominal = read_u16(data + 30U);
    block.jb_maximum = read_u16(data + 32U);
    block.jb_abs_max = read_u16(data + 34U);
    out = block;
    return true;
}

struct RleSegment {
    bool bit_vector;
    uint16_t length;
};

std::vector<uint16_t> build_rle_chunks(const std::vector<bool>& received) {
    const size_t packet_count = received.size();
    std::vector<uint16_t> chunks;
    if (packet_count == 0U) {
        chunks.push_back(0U);
        chunks.push_back(0U);
        return chunks;
    }

    std::vector<uint16_t> run_length(
        packet_count, static_cast<uint16_t>(1U));
    for (size_t index = packet_count - 1U; index > 0U; --index) {
        const size_t current = index - 1U;
        if (received[current] != received[index]) {
            run_length[current] = 1U;
        } else {
            const uint32_t extended =
                static_cast<uint32_t>(run_length[index]) + 1U;
            run_length[current] = static_cast<uint16_t>(
                std::min<uint32_t>(extended, kRunMaxLength));
        }
    }

    const uint32_t inf = std::numeric_limits<uint32_t>::max();
    std::vector<uint32_t> cost(packet_count + 1U, inf);
    std::vector<RleSegment> choice(packet_count, RleSegment{false, 0U});
    cost[packet_count] = 0U;

    for (size_t reverse = packet_count; reverse > 0U; --reverse) {
        const size_t position = reverse - 1U;
        uint32_t best = inf;
        RleSegment best_choice{false, 0U};

        const size_t remaining = packet_count - position;
        const size_t max_bit_vector =
            std::min<size_t>(remaining, kBitVectorBits);
        for (size_t length = max_bit_vector; length > 0U; --length) {
            const uint32_t candidate =
                1U + cost[position + length];
            if (candidate < best) {
                best = candidate;
                best_choice.bit_vector = true;
                best_choice.length = static_cast<uint16_t>(length);
            }
        }

        const uint32_t max_run = std::min<uint32_t>(
            run_length[position], static_cast<uint32_t>(kRunMaxLength));
        const uint32_t candidate = 1U + cost[position + max_run];
        if (candidate < best) {
            best = candidate;
            best_choice.bit_vector = false;
            best_choice.length = static_cast<uint16_t>(max_run);
        }
        cost[position] = best;
        choice[position] = best_choice;
    }

    size_t position = 0;
    size_t non_null_chunks = 0;
    while (position < packet_count) {
        const RleSegment segment = choice[position];
        if (segment.length == 0U) {
            // Every reachable state must have a choice; this is defensive.
            chunks.clear();
            chunks.push_back(0U);
            chunks.push_back(0U);
            return chunks;
        }
        if (segment.bit_vector) {
            uint16_t bits = 0U;
            for (uint16_t index = 0; index < segment.length; ++index) {
                bits = static_cast<uint16_t>(bits << 1U);
                if (received[position + index]) {
                    bits = static_cast<uint16_t>(bits | 1U);
                }
            }
            const uint16_t shift =
                static_cast<uint16_t>(15U - segment.length);
            const uint16_t word = static_cast<uint16_t>(
                0x8000U | static_cast<uint16_t>(bits << shift));
            chunks.push_back(word);
        } else {
            const uint16_t status_bit =
                received[position] ? static_cast<uint16_t>(0x4000U)
                                   : static_cast<uint16_t>(0U);
            const uint16_t word = static_cast<uint16_t>(
                status_bit |
                (static_cast<uint16_t>(segment.length) & 0x3FFFU));
            chunks.push_back(word);
        }
        non_null_chunks += 1U;
        position += segment.length;
    }

    if ((non_null_chunks & 1U) != 0U) {
        chunks.push_back(0U);
    } else {
        chunks.push_back(0U);
        chunks.push_back(0U);
    }
    return chunks;
}

}  // namespace

uint32_t reported_packet_count(uint16_t begin_seq,
                               uint16_t end_seq,
                               uint8_t thinning) {
    const uint16_t distance =
        static_cast<uint16_t>(end_seq - begin_seq);
    if (distance == 0U) {
        return 0U;
    }
    if (thinning > 15U) {
        return 0U;
    }
    const uint32_t step =
        (thinning == 0U)
            ? 1U
            : (static_cast<uint32_t>(1U) << static_cast<uint32_t>(thinning));
    const uint32_t begin = static_cast<uint32_t>(begin_seq);
    const uint32_t offset =
        (step - (begin % step)) % step;
    if (offset >= static_cast<uint32_t>(distance)) {
        return 0U;
    }
    return 1U +
           (static_cast<uint32_t>(distance) - offset - 1U) / step;
}

std::vector<uint16_t> encode_rle_chunks(const std::vector<bool>& received) {
    return build_rle_chunks(received);
}

std::vector<uint16_t> encode_rle_optimal(const std::vector<bool>& received) {
    return build_rle_chunks(received);
}

std::vector<uint16_t> encode_rle(const std::vector<bool>& received) {
    return build_rle_chunks(received);
}

std::vector<uint16_t> encode_loss_rle(const std::vector<bool>& received) {
    return build_rle_chunks(received);
}

std::vector<uint16_t> encode_duplicate_rle(
    const std::vector<bool>& received) {
    return build_rle_chunks(received);
}

bool decode_rle_chunks(const std::vector<uint16_t>& chunks,
                       std::size_t expected_packets,
                       std::vector<bool>& received,
                       std::string* error) {
    received.clear();
    received.reserve(expected_packets);
    bool terminated = false;

    for (const uint16_t word : chunks) {
        if (word == 0U) {
            terminated = true;
            continue;
        }
        if (terminated) {
            return set_error(error,
                             "non-null RLE chunk follows a terminating null");
        }

        if ((word & 0x8000U) != 0U) {
            if (received.size() >= expected_packets) {
                return set_error(error,
                                 "RLE bit-vector follows the end of the trace");
            }
            const uint16_t bits = static_cast<uint16_t>(word & 0x7FFFU);
            for (uint16_t shift = 15U; shift > 0U; --shift) {
                const uint32_t bit_index = shift - 1U;
                const bool bit =
                    ((bits >> static_cast<uint32_t>(bit_index)) & 1U) != 0U;
                if (received.size() < expected_packets) {
                    received.push_back(bit);
                } else if (bit) {
                    return set_error(
                        error,
                        "non-zero padding in final RLE bit-vector chunk");
                }
            }
        } else {
            const uint16_t run_length =
                static_cast<uint16_t>(word & 0x3FFFU);
            if (run_length == 0U) {
                return set_error(error, "zero-length RLE run");
            }
            if (received.size() + run_length > expected_packets) {
                return set_error(error,
                                 "RLE run extends beyond the trace");
            }
            const bool status =
                (word & 0x4000U) != 0U;
            for (uint16_t index = 0; index < run_length; ++index) {
                received.push_back(status);
            }
        }
    }

    if (!terminated) {
        return set_error(error,
                         "RLE chunk list has no terminating null chunk");
    }
    if (received.size() != expected_packets) {
        return set_error(error,
                         "RLE chunk list does not cover the complete trace");
    }
    return true;
}

bool decode_rle(const std::vector<uint16_t>& chunks,
                std::size_t expected_packets,
                std::vector<bool>& received,
                std::string* error) {
    return decode_rle_chunks(chunks, expected_packets, received, error);
}

bool decode_loss_rle(const std::vector<uint16_t>& chunks,
                     std::size_t expected_packets,
                     std::vector<bool>& received,
                     std::string* error) {
    return decode_rle_chunks(chunks, expected_packets, received, error);
}

bool decode_duplicate_rle(const std::vector<uint16_t>& chunks,
                          std::size_t expected_packets,
                          std::vector<bool>& received,
                          std::string* error) {
    return decode_rle_chunks(chunks, expected_packets, received, error);
}

namespace {

std::optional<uint16_t> end_sequence_for_statuses(
    uint16_t begin_seq,
    std::size_t status_count,
    uint8_t thinning,
    std::string* error) {
    if (thinning > 15U) {
        set_error(error, "thinning must be in the range 0..15");
        return std::nullopt;
    }
    const uint64_t step =
        static_cast<uint64_t>(1U)
        << static_cast<uint64_t>(thinning);
    const uint64_t distance =
        static_cast<uint64_t>(status_count) * step;
    if (distance > 65535U) {
        set_error(error,
                  "RLE status count cannot be represented in one sequence window");
        return std::nullopt;
    }
    return static_cast<uint16_t>(
        (static_cast<uint32_t>(begin_seq) +
         static_cast<uint32_t>(distance)) &
         0xFFFFU);
}

}  // namespace

std::optional<LossRleReportBlock> make_loss_rle_block(
    uint32_t ssrc,
    uint16_t begin_seq,
    const std::vector<bool>& received,
    uint8_t thinning,
    std::string* error) {
    const auto end_seq =
        end_sequence_for_statuses(begin_seq, received.size(), thinning, error);
    if (!end_seq.has_value()) {
        return std::nullopt;
    }
    LossRleReportBlock block;
    block.ssrc = ssrc;
    block.begin_seq = begin_seq;
    block.end_seq = *end_seq;
    block.thinning = thinning;
    block.received = received;
    return block;
}

std::optional<DuplicateRleReportBlock> make_duplicate_rle_block(
    uint32_t ssrc,
    uint16_t begin_seq,
    const std::vector<bool>& received,
    uint8_t thinning,
    std::string* error) {
    const auto end_seq =
        end_sequence_for_statuses(begin_seq, received.size(), thinning, error);
    if (!end_seq.has_value()) {
        return std::nullopt;
    }
    DuplicateRleReportBlock block;
    block.ssrc = ssrc;
    block.begin_seq = begin_seq;
    block.end_seq = *end_seq;
    block.thinning = thinning;
    block.received = received;
    return block;
}

std::optional<LossRleReportBlock> build_loss_rle_block(
    uint32_t ssrc,
    uint16_t begin_seq,
    const std::vector<bool>& received,
    uint8_t thinning,
    std::string* error) {
    return make_loss_rle_block(
        ssrc, begin_seq, received, thinning, error);
}

std::optional<DuplicateRleReportBlock> build_duplicate_rle_block(
    uint32_t ssrc,
    uint16_t begin_seq,
    const std::vector<bool>& received,
    uint8_t thinning,
    std::string* error) {
    return make_duplicate_rle_block(
        ssrc, begin_seq, received, thinning, error);
}

bool serialize_block(const ReportBlock& block,
                     std::vector<uint8_t>& out,
                     std::string* error) {
    return std::visit(
        [&](const auto& value) -> bool {
            using Value = std::decay_t<decltype(value)>;
            if constexpr (std::is_same_v<Value, LossRleReportBlock>) {
                return serialize_rle(value, BlockType::LossRle, out, error);
            } else if constexpr (
                std::is_same_v<Value, DuplicateRleReportBlock>) {
                return serialize_rle(value, BlockType::DuplicateRle, out, error);
            } else if constexpr (
                std::is_same_v<Value, PacketReceiptTimesReportBlock>) {
                return serialize_receipt_times(value, out, error);
            } else if constexpr (
                std::is_same_v<Value, StatisticsSummaryReportBlock>) {
                return serialize_statistics_summary(value, out, error);
            } else if constexpr (
                std::is_same_v<Value, VoipMetricsReportBlock>) {
                return serialize_voip_metrics(value, out, error);
            } else {
                return serialize_unknown(value, out, error);
            }
        },
        block);
}

std::vector<uint8_t> serialize_block(const ReportBlock& block) {
    std::vector<uint8_t> out;
    std::string error;
    if (!serialize_block(block, out, &error)) {
        throw XrError(error);
    }
    return out;
}

std::vector<uint8_t> serialize(const ReportBlock& block) {
    return serialize_block(block);
}

bool parse_block(const uint8_t* data,
                 std::size_t size,
                 ReportBlock& out,
                 std::string* error) {
    if (data == nullptr || size < 4U || size % 4U != 0U) {
        return set_error(error,
                         "report block must be a non-empty multiple of 4 bytes");
    }
    const uint16_t length_words = read_u16(data + 2U);
    const size_t declared =
        (static_cast<size_t>(length_words) + 1U) * 4U;
    if (declared != size) {
        return set_error(error,
                         "report block length does not match the supplied bytes");
    }

    const uint8_t block_type = data[0];
    switch (static_cast<BlockType>(block_type)) {
    case BlockType::LossRle:
        return parse_rle(data, size, BlockType::LossRle, out, error);
    case BlockType::DuplicateRle:
        return parse_rle(data, size, BlockType::DuplicateRle, out, error);
    case BlockType::PacketReceiptTimes:
        return parse_receipt_times(data, size, out, error);
    case BlockType::StatisticsSummary:
        return parse_statistics_summary(data, size, out, error);
    case BlockType::VoipMetrics:
        return parse_voip_metrics(data, size, out, error);
    default:
        break;
    }

    UnknownReportBlock unknown;
    unknown.block_type = block_type;
    unknown.type_specific = data[1];
    unknown.payload.assign(data + 4U, data + size);
    out = std::move(unknown);
    return true;
}

std::optional<ReportBlock> parse_block(const uint8_t* data, std::size_t size) {
    ReportBlock block;
    if (!parse_block(data, size, block, nullptr)) {
        return std::nullopt;
    }
    return block;
}

bool parse_block(const std::vector<uint8_t>& data,
                 ReportBlock& out,
                 std::string* error) {
    return parse_block(data.data(), data.size(), out, error);
}

std::optional<ReportBlock> parse_block(const std::vector<uint8_t>& data) {
    return parse_block(data.data(), data.size());
}

bool serialize_packet(const RtcpXrPacket& packet,
                      std::vector<uint8_t>& out,
                      std::string* error) {
    out.clear();
    std::vector<uint8_t> blocks;
    for (const ReportBlock& block : packet.blocks) {
        std::vector<uint8_t> encoded;
        if (!serialize_block(block, encoded, error)) {
            return false;
        }
        blocks.insert(blocks.end(), encoded.begin(), encoded.end());
    }

    const size_t total_bytes = 8U + blocks.size();
    if (total_bytes % 4U != 0U) {
        return set_error(error, "XR packet is not 32-bit aligned");
    }
    const size_t total_words = total_bytes / 4U;
    if (total_words > 65536U) {
        return set_error(error, "XR packet is too large");
    }

    out.clear();
    out.reserve(total_bytes);
    out.push_back(static_cast<uint8_t>(
        (kRtcpVersion << 6U) |
        static_cast<uint8_t>(0U)));
    out.push_back(kRtcpXrPacketType);
    append_u16(out, static_cast<uint16_t>(total_words - 1U));
    append_u32(out, packet.sender_ssrc);
    out.insert(out.end(), blocks.begin(), blocks.end());
    return true;
}

std::vector<uint8_t> serialize_packet(const RtcpXrPacket& packet) {
    std::vector<uint8_t> out;
    std::string error;
    if (!serialize_packet(packet, out, &error)) {
        throw XrError(error);
    }
    return out;
}

std::vector<uint8_t> serialize(const RtcpXrPacket& packet) {
    return serialize_packet(packet);
}

std::vector<uint8_t> encode(const RtcpXrPacket& packet) {
    return serialize_packet(packet);
}

std::vector<uint8_t> encode(const ReportBlock& block) {
    return serialize_block(block);
}

bool parse_packet(const uint8_t* data,
                  std::size_t size,
                  RtcpXrPacket& out,
                  std::string* error) {
    if (data == nullptr || size < 8U) {
        return set_error(error, "XR packet is shorter than the RTCP header");
    }
    const uint8_t version = static_cast<uint8_t>((data[0] >> 6U) & 0x03U);
    if (version != kRtcpVersion) {
        return set_error(error, "unsupported RTCP version");
    }
    if (data[1] != kRtcpXrPacketType) {
        return set_error(error, "RTCP packet type is not XR (207)");
    }

    const uint16_t length_words = read_u16(data + 2U);
    const size_t declared =
        (static_cast<size_t>(length_words) + 1U) * 4U;
    if (declared < 8U) {
        return set_error(error, "invalid XR packet length");
    }
    if (size != declared) {
        return set_error(error,
                         "supplied bytes do not exactly match the XR packet length");
    }

    const bool padded = (data[0] & 0x20U) != 0U;
    size_t payload_end = declared;
    if (padded) {
        const uint8_t padding = data[declared - 1U];
        if (padding == 0U || padding > declared - 8U) {
            return set_error(error, "invalid RTCP padding length");
        }
        payload_end -= static_cast<size_t>(padding);
    }

    RtcpXrPacket packet;
    packet.sender_ssrc = read_u32(data + 4U);
    size_t offset = 8U;
    while (offset < payload_end) {
        if (payload_end - offset < 4U) {
            return set_error(error, "truncated report block header");
        }
        const uint16_t block_length = read_u16(data + offset + 2U);
        const size_t block_bytes =
            (static_cast<size_t>(block_length) + 1U) * 4U;
        if (block_bytes > payload_end - offset) {
            return set_error(
                error,
                "report block length exceeds the XR packet boundary");
        }
        ReportBlock block;
        if (!parse_block(data + offset, block_bytes, block, error)) {
            return false;
        }
        packet.blocks.push_back(std::move(block));
        offset += block_bytes;
    }
    if (offset != payload_end) {
        return set_error(error, "report blocks do not fill the XR packet");
    }
    out = std::move(packet);
    return true;
}

std::optional<RtcpXrPacket> parse_packet(const uint8_t* data,
                                         std::size_t size) {
    RtcpXrPacket packet;
    if (!parse_packet(data, size, packet, nullptr)) {
        return std::nullopt;
    }
    return packet;
}

std::optional<RtcpXrPacket> parse(const uint8_t* data,
                                  std::size_t size) {
    return parse_packet(data, size);
}

std::optional<RtcpXrPacket> decode(const uint8_t* data, std::size_t size) {
    return parse_packet(data, size);
}

std::optional<RtcpXrPacket> deserialize(const uint8_t* data, std::size_t size) {
    return parse_packet(data, size);
}

bool parse_packet(const std::vector<uint8_t>& data,
                  RtcpXrPacket& out,
                  std::string* error) {
    return parse_packet(data.data(), data.size(), out, error);
}

std::optional<RtcpXrPacket> parse_packet(const std::vector<uint8_t>& data) {
    return parse_packet(data.data(), data.size());
}

std::optional<RtcpXrPacket> parse(const std::vector<uint8_t>& data) {
    return parse_packet(data.data(), data.size());
}

std::optional<RtcpXrPacket> decode(const std::vector<uint8_t>& data) {
    return parse_packet(data.data(), data.size());
}

std::optional<RtcpXrPacket> deserialize(const std::vector<uint8_t>& data) {
    return parse_packet(data.data(), data.size());
}

GminBurstGapAnalyzer::GminBurstGapAnalyzer(uint8_t gmin_packets,
                                           double packet_spacing_ms)
    : gmin_packets_(gmin_packets),
      packet_spacing_ms_(std::max(0.0, packet_spacing_ms)),
      window_start_ms_(0.0),
      next_timestamp_ms_(0.0),
      window_started_(false) {}

void GminBurstGapAnalyzer::begin_window(double start_time_ms) {
    events_.clear();
    window_start_ms_ = start_time_ms;
    next_timestamp_ms_ = start_time_ms;
    window_started_ = true;
}

void GminBurstGapAnalyzer::on_packet(PacketStatus status,
                                     double timestamp_ms) {
    if (!window_started_) {
        begin_window(timestamp_ms);
    }
    const double event_time = std::max(timestamp_ms, window_start_ms_);
    events_.push_back(Event{status, event_time});
    next_timestamp_ms_ = event_time + packet_spacing_ms_;
}

void GminBurstGapAnalyzer::on_packet(PacketStatus status) {
    if (!window_started_) {
        begin_window(0.0);
    }
    const double event_time = next_timestamp_ms_;
    events_.push_back(Event{status, event_time});
    next_timestamp_ms_ = event_time + packet_spacing_ms_;
}

void GminBurstGapAnalyzer::on_packet(bool received, double timestamp_ms) {
    on_packet(received ? PacketStatus::Received : PacketStatus::Lost,
              timestamp_ms);
}

void GminBurstGapAnalyzer::on_packet(bool received) {
    on_packet(received ? PacketStatus::Received : PacketStatus::Lost);
}

void GminBurstGapAnalyzer::clear() {
    events_.clear();
    window_start_ms_ = 0.0;
    next_timestamp_ms_ = 0.0;
    window_started_ = false;
}

void GminBurstGapAnalyzer::set_packet_spacing_ms(double value) {
    packet_spacing_ms_ = std::max(0.0, value);
}

BurstGapMetrics GminBurstGapAnalyzer::metrics() const {
    double report_end = window_start_ms_;
    if (!events_.empty()) {
        report_end = events_.back().timestamp_ms + packet_spacing_ms_;
    }
    return metrics(report_end);
}

BurstGapMetrics GminBurstGapAnalyzer::metrics(double report_end_ms) const {
    BurstGapMetrics result;
    if (events_.empty()) {
        return result;
    }

    const double last_event_time = events_.back().timestamp_ms;
    const double report_end = std::max(
        std::max(report_end_ms, window_start_ms_),
        last_event_time + packet_spacing_ms_);

    const size_t packet_count = events_.size();
    if (packet_count > static_cast<size_t>(kMaxPointerCount)) {
        return result;
    }
    const uint32_t total = static_cast<uint32_t>(packet_count);
    result.packets_expected = total;

    for (const Event& event : events_) {
        if (event.status == PacketStatus::Received) {
            result.packets_received += 1U;
        } else if (event.status == PacketStatus::Lost) {
            result.packets_lost += 1U;
        } else {
            result.packets_discarded += 1U;
        }
    }

    std::vector<size_t> bad_indices;
    bad_indices.reserve(static_cast<size_t>(result.packets_lost) +
                        static_cast<size_t>(result.packets_discarded));
    for (size_t index = 0; index < packet_count; ++index) {
        if (events_[index].status != PacketStatus::Received) {
            bad_indices.push_back(index);
        }
    }

    std::vector<std::pair<size_t, size_t>> bursts;
    if (!bad_indices.empty()) {
        const size_t split_threshold =
            std::max<size_t>(1U, static_cast<size_t>(gmin_packets_));
        size_t group_start = bad_indices[0];
        size_t previous_bad = bad_indices[0];
        size_t group_size = 1U;
        for (size_t index = 1; index < bad_indices.size(); ++index) {
            const size_t current_bad = bad_indices[index];
            const size_t received_between =
                current_bad - previous_bad - 1U;
            if (received_between >= split_threshold) {
                if (group_size >= 2U) {
                    bursts.emplace_back(group_start, previous_bad);
                }
                group_start = current_bad;
                group_size = 1U;
            } else {
                group_size += 1U;
            }
            previous_bad = current_bad;
        }
        if (group_size >= 2U) {
            bursts.emplace_back(group_start, previous_bad);
        }
    }

    result.burst_count = static_cast<uint32_t>(bursts.size());
    uint64_t burst_duration_sum = 0U;
    for (const auto& burst : bursts) {
        const size_t first = burst.first;
        const size_t last = burst.second;
        const uint32_t burst_packets =
            static_cast<uint32_t>(last - first + 1U);
        result.burst_packets += burst_packets;

        for (size_t index = first; index <= last; ++index) {
            if (events_[index].status == PacketStatus::Lost) {
                result.packets_lost_in_bursts += 1U;
            } else if (events_[index].status == PacketStatus::Discarded) {
                result.packets_discarded_in_bursts += 1U;
            }
        }

        const double duration =
            (events_[last].timestamp_ms + packet_spacing_ms_) -
            events_[first].timestamp_ms;
        if (duration > 0.0) {
            burst_duration_sum += static_cast<uint64_t>(
                std::round(duration));
        }
    }
    result.burst_duration =
        mean_duration(burst_duration_sum, result.burst_count);

    result.gap_packets = total - result.burst_packets;
    result.packets_lost_in_gaps =
        result.packets_lost - result.packets_lost_in_bursts;
    result.packets_discarded_in_gaps =
        result.packets_discarded - result.packets_discarded_in_bursts;

    uint64_t gap_duration_sum = 0U;
    if (bursts.empty()) {
        const double duration = report_end - window_start_ms_;
        if (duration > 0.0) {
            result.gap_count = 1U;
            gap_duration_sum += static_cast<uint64_t>(std::round(duration));
        }
    } else {
        double previous_burst_end = window_start_ms_;
        for (const auto& burst : bursts) {
            const double burst_start = events_[burst.first].timestamp_ms;
            const double duration = burst_start - previous_burst_end;
            if (duration > 0.0) {
                result.gap_count += 1U;
                gap_duration_sum +=
                    static_cast<uint64_t>(std::round(duration));
            }
            previous_burst_end =
                events_[burst.second].timestamp_ms + packet_spacing_ms_;
        }
        const double final_duration = report_end - previous_burst_end;
        if (final_duration > 0.0) {
            result.gap_count += 1U;
            gap_duration_sum +=
                static_cast<uint64_t>(std::round(final_duration));
        }
    }
    result.gap_duration =
        mean_duration(gap_duration_sum, result.gap_count);

    result.loss_rate = fixed_fraction(result.packets_lost, total);
    result.discard_rate = fixed_fraction(result.packets_discarded, total);
    result.burst_density = fixed_fraction(
        result.packets_lost_in_bursts + result.packets_discarded_in_bursts,
        result.burst_packets);
    result.gap_density = fixed_fraction(
        result.packets_lost_in_gaps + result.packets_discarded_in_gaps,
        result.gap_packets);
    return result;
}

BurstGapMetrics GminBurstGapAnalyzer::finish_window(double report_end_ms) {
    BurstGapMetrics result = metrics(report_end_ms);
    begin_window(report_end_ms);
    return result;
}

void GminBurstGapAnalyzer::fill_voip_metrics(
    VoipMetricsReportBlock& block) const {
    const BurstGapMetrics metrics_value = metrics();
    block.loss_rate = metrics_value.loss_rate;
    block.discard_rate = metrics_value.discard_rate;
    block.burst_density = metrics_value.burst_density;
    block.gap_density = metrics_value.gap_density;
    block.burst_duration = metrics_value.burst_duration;
    block.gap_duration = metrics_value.gap_duration;
    block.gmin = gmin_packets_;
}

BurstGapMetrics analyze_burst_gap(const std::vector<PacketStatus>& statuses,
                                  uint8_t gmin_packets,
                                  double packet_spacing_ms,
                                  double window_start_ms,
                                  double report_end_ms) {
    GminBurstGapAnalyzer analyzer(gmin_packets, packet_spacing_ms);
    analyzer.begin_window(window_start_ms);
    for (const PacketStatus status : statuses) {
        analyzer.on_packet(status);
    }
    if (report_end_ms < 0.0) {
        const double expected_end =
            window_start_ms +
            static_cast<double>(statuses.size()) * packet_spacing_ms;
        return analyzer.metrics(expected_end);
    }
    return analyzer.metrics(report_end_ms);
}

BurstGapMetrics analyze_burst_gap(const std::vector<bool>& received,
                                  uint8_t gmin_packets,
                                  double packet_spacing_ms,
                                  double window_start_ms,
                                  double report_end_ms) {
    GminBurstGapAnalyzer analyzer(gmin_packets, packet_spacing_ms);
    analyzer.begin_window(window_start_ms);
    for (const bool status : received) {
        analyzer.on_packet(status);
    }
    if (report_end_ms < 0.0) {
        const double expected_end =
            window_start_ms +
            static_cast<double>(received.size()) * packet_spacing_ms;
        return analyzer.metrics(expected_end);
    }
    return analyzer.metrics(report_end_ms);
}

}  // namespace rtcp_xr
