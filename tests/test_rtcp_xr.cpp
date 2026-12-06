#include "rtcp_xr/rtcp_xr.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <iostream>
#include <limits>
#include <random>
#include <string>
#include <variant>
#include <vector>

namespace {

int failures = 0;

#define CHECK(condition)                                                       \
    do {                                                                       \
        if (!(condition)) {                                                    \
            std::cerr << __FILE__ << ':' << __LINE__                           \
                      << ": check failed: " #condition << '\n';                \
            ++failures;                                                        \
        }                                                                      \
    } while (false)

std::size_t non_null_chunk_count(const std::vector<uint16_t>& chunks) {
    std::size_t count = 0;
    for (const uint16_t word : chunks) {
        if (word != 0U) {
            ++count;
        }
    }
    return count;
}

std::size_t brute_force_min_chunks(const std::vector<bool>& statuses) {
    const std::size_t size = statuses.size();
    if (size == 0U) {
        return 0U;
    }
    const int inf = std::numeric_limits<int>::max() / 4;
    std::vector<int> cost(size + 1U, inf);
    cost[size] = 0;
    for (std::size_t reverse = size; reverse > 0U; --reverse) {
        const std::size_t position = reverse - 1U;
        int best = inf;
        const std::size_t max_bit_vector =
            std::min<std::size_t>(size - position, 15U);
        for (std::size_t length = 1U; length <= max_bit_vector; ++length) {
            best = std::min(best, 1 + cost[position + length]);
        }
        std::size_t run = 1U;
        while (position + run < size &&
               statuses[position + run] == statuses[position] &&
               run < 16383U) {
            ++run;
        }
        for (std::size_t length = 1U; length <= run; ++length) {
            best = std::min(best, 1 + cost[position + length]);
        }
        cost[position] = best;
    }
    return static_cast<std::size_t>(cost[0]);
}

void check_rle_round_trip(const std::vector<bool>& statuses) {
    const std::vector<uint16_t> chunks =
        rtcp_xr::encode_rle_chunks(statuses);
    CHECK(chunks.size() % 2U == 0U);
    CHECK(!chunks.empty());
    CHECK(chunks.back() == 0U);

    std::vector<bool> decoded;
    std::string error;
    CHECK(rtcp_xr::decode_rle_chunks(
        chunks, statuses.size(), decoded, &error));
    CHECK(error.empty());
    CHECK(decoded == statuses);

    const std::size_t min_chunks =
        (statuses.size() <= 192U) ? brute_force_min_chunks(statuses)
                                  : non_null_chunk_count(chunks);
    CHECK(non_null_chunk_count(chunks) == min_chunks);
    if (statuses.size() <= 192U) {
        const std::size_t padding_chunks =
            (min_chunks % 2U == 0U) ? 2U : 1U;
        CHECK(chunks.size() == min_chunks + padding_chunks);
    }
}

std::vector<bool> make_burst_trace(std::size_t size) {
    std::vector<bool> statuses(size, true);
    const std::vector<std::size_t> burst_starts = {
        200U, 700U, 1250U, 1800U, 2400U, 3000U, 3600U, 4200U};
    for (const std::size_t start : burst_starts) {
        for (std::size_t index = start;
             index < start + 8U && index < size;
             ++index) {
            statuses[index] = false;
        }
    }
    return statuses;
}

std::vector<bool> make_uniform_trace(std::size_t size, double loss_probability) {
    std::mt19937 generator(0xC0FFEEU);
    std::uniform_real_distribution<double> distribution(0.0, 1.0);
    std::vector<bool> statuses(size, true);
    for (std::size_t index = 0; index < size; ++index) {
        statuses[index] = distribution(generator) >= loss_probability;
    }
    return statuses;
}

rtcp_xr::RtcpXrPacket all_block_packet() {
    rtcp_xr::RtcpXrPacket packet;
    packet.sender_ssrc = 0x01020304U;

    rtcp_xr::LossRleReportBlock loss;
    loss.ssrc = 0xA0B0C0D0U;
    loss.begin_seq = 65530U;
    loss.end_seq = 14U;
    loss.thinning = 0U;
    loss.received = std::vector<bool>(20U, true);
    loss.received[3U] = false;
    loss.received[17U] = false;
    packet.blocks.push_back(loss);

    rtcp_xr::DuplicateRleReportBlock duplicate;
    duplicate.ssrc = 0x11223344U;
    duplicate.begin_seq = 65528U;
    duplicate.end_seq = 24U;
    duplicate.thinning = 3U;
    duplicate.received = std::vector<bool>(4U, false);
    duplicate.received[2U] = true;
    packet.blocks.push_back(duplicate);

    rtcp_xr::PacketReceiptTimesReportBlock receipt;
    receipt.ssrc = 0x55667788U;
    receipt.begin_seq = 65532U;
    receipt.end_seq = 16U;
    receipt.thinning = 2U;
    receipt.receipt_times = {1000U, 1010U, 1020U, 1030U, 1040U};
    packet.blocks.push_back(receipt);

    rtcp_xr::StatisticsSummaryReportBlock summary;
    summary.ssrc = 0x99AABBCCU;
    summary.begin_seq = 65530U;
    summary.end_seq = 5U;
    summary.loss_reports = true;
    summary.duplicate_reports = true;
    summary.jitter_reports = true;
    summary.ttl_or_hop_limit = rtcp_xr::TtlOrHopLimit::Ipv6HopLimit;
    summary.lost_packets = 11U;
    summary.dup_packets = 3U;
    summary.min_jitter = 1U;
    summary.max_jitter = 99U;
    summary.mean_jitter = 42U;
    summary.dev_jitter = 7U;
    summary.min_ttl_or_hl = 54U;
    summary.max_ttl_or_hl = 64U;
    summary.mean_ttl_or_hl = 60U;
    summary.dev_ttl_or_hl = 2U;
    packet.blocks.push_back(summary);

    rtcp_xr::VoipMetricsReportBlock voip;
    voip.ssrc = 0xDEADBEEFU;
    voip.loss_rate = 12U;
    voip.discard_rate = 8U;
    voip.burst_density = 85U;
    voip.gap_density = 10U;
    voip.burst_duration = 120U;
    voip.gap_duration = 255U;
    voip.round_trip_delay = 40U;
    voip.end_system_delay = 75U;
    voip.signal_level = -18;
    voip.noise_level = -60;
    voip.rerl = 20U;
    voip.gmin = 16U;
    voip.r_factor = 90U;
    voip.ext_r_factor = 88U;
    voip.mos_lq = 45U;
    voip.mos_cq = 43U;
    voip.rx_config = 2U;
    voip.reserved = 0U;
    voip.jb_nominal = 40U;
    voip.jb_maximum = 120U;
    voip.jb_abs_max = 200U;
    packet.blocks.push_back(voip);

    rtcp_xr::UnknownReportBlock unknown;
    unknown.block_type = 200U;
    unknown.type_specific = 0x5AU;
    unknown.payload = {1U, 2U, 3U, 4U, 5U, 6U, 7U, 8U};
    packet.blocks.push_back(unknown);
    return packet;
}

void test_rle_codec() {
    check_rle_round_trip({});

    std::vector<bool> all_received(16390U, true);
    check_rle_round_trip(all_received);

    std::vector<bool> all_lost(16390U, false);
    check_rle_round_trip(all_lost);

    std::vector<bool> rfc_example(45U, true);
    rfc_example[21U] = false;
    rfc_example[23U] = false;
    check_rle_round_trip(rfc_example);

    std::mt19937 generator(0x3611U);
    std::uniform_int_distribution<int> length_distribution(0, 120);
    std::uniform_int_distribution<int> probability_distribution(0, 100);
    for (unsigned trial = 0; trial < 400U; ++trial) {
        const int length = length_distribution(generator);
        const int probability = probability_distribution(generator);
        std::vector<bool> statuses(static_cast<std::size_t>(length), true);
        for (std::size_t index = 0; index < statuses.size(); ++index) {
            statuses[index] =
                static_cast<int>(generator() % 100U) >= probability;
        }
        check_rle_round_trip(statuses);
    }

    const std::vector<bool> burst_trace = make_burst_trace(8192U);
    const std::vector<bool> uniform_trace =
        make_uniform_trace(8192U, 0.10);
    check_rle_round_trip(burst_trace);
    check_rle_round_trip(uniform_trace);
    const std::size_t burst_words =
        rtcp_xr::encode_rle_chunks(burst_trace).size();
    const std::size_t uniform_words =
        rtcp_xr::encode_rle_chunks(uniform_trace).size();
    CHECK(burst_words < uniform_words);
    CHECK(burst_words * 2U < uniform_words);
}

void test_rle_decode_rejects_malformed_chunks() {
    std::vector<bool> decoded;
    std::string error;

    std::vector<uint16_t> no_terminator = {0x8000U};
    CHECK(!rtcp_xr::decode_rle_chunks(
        no_terminator, 1U, decoded, &error));
    CHECK(!error.empty());

    std::vector<uint16_t> overrun = {
        static_cast<uint16_t>(0x0004U), 0U, 0U};
    CHECK(!rtcp_xr::decode_rle_chunks(overrun, 3U, decoded, &error));
    CHECK(!error.empty());

    std::vector<uint16_t> bad_padding = {
        static_cast<uint16_t>(0x8000U | 0x0001U), 0U, 0U};
    CHECK(!rtcp_xr::decode_rle_chunks(
        bad_padding, 3U, decoded, &error));
    CHECK(!error.empty());

    std::vector<uint16_t> after_null = {
        static_cast<uint16_t>(0x8000U), 0U,
        static_cast<uint16_t>(0x0001U), 0U};
    CHECK(!rtcp_xr::decode_rle_chunks(
        after_null, 1U, decoded, &error));
    CHECK(!error.empty());
}

void test_packet_round_trip_and_all_blocks() {
    const rtcp_xr::RtcpXrPacket packet = all_block_packet();
    const std::vector<uint8_t> bytes = rtcp_xr::serialize_packet(packet);
    CHECK(bytes.size() == 8U + 20U + 16U + 32U + 40U + 36U + 12U);

    rtcp_xr::RtcpXrPacket parsed;
    std::string error;
    CHECK(rtcp_xr::parse_packet(bytes, parsed, &error));
    CHECK(error.empty());
    CHECK(parsed.sender_ssrc == packet.sender_ssrc);
    CHECK(parsed.blocks.size() == 6U);

    CHECK(std::holds_alternative<rtcp_xr::LossRleReportBlock>(
        parsed.blocks[0U]));
    CHECK(std::holds_alternative<rtcp_xr::DuplicateRleReportBlock>(
        parsed.blocks[1U]));
    CHECK(std::holds_alternative<rtcp_xr::PacketReceiptTimesReportBlock>(
        parsed.blocks[2U]));
    CHECK(std::holds_alternative<rtcp_xr::StatisticsSummaryReportBlock>(
        parsed.blocks[3U]));
    CHECK(std::holds_alternative<rtcp_xr::VoipMetricsReportBlock>(
        parsed.blocks[4U]));
    CHECK(std::holds_alternative<rtcp_xr::UnknownReportBlock>(
        parsed.blocks[5U]));

    const auto& loss =
        std::get<rtcp_xr::LossRleReportBlock>(parsed.blocks[0U]);
    const auto& expected_loss =
        std::get<rtcp_xr::LossRleReportBlock>(packet.blocks[0U]);
    CHECK(loss.ssrc == expected_loss.ssrc);
    CHECK(loss.begin_seq == expected_loss.begin_seq);
    CHECK(loss.end_seq == expected_loss.end_seq);
    CHECK(loss.received == expected_loss.received);

    const auto& duplicate =
        std::get<rtcp_xr::DuplicateRleReportBlock>(parsed.blocks[1U]);
    CHECK(duplicate.thinning == 3U);
    CHECK(duplicate.received ==
          std::vector<bool>({false, false, true, false}));

    const auto& receipt =
        std::get<rtcp_xr::PacketReceiptTimesReportBlock>(parsed.blocks[2U]);
    CHECK(receipt.receipt_times ==
          std::vector<uint32_t>({1000U, 1010U, 1020U, 1030U, 1040U}));

    const auto& summary =
        std::get<rtcp_xr::StatisticsSummaryReportBlock>(parsed.blocks[3U]);
    CHECK(summary.loss_reports);
    CHECK(summary.duplicate_reports);
    CHECK(summary.jitter_reports);
    CHECK(summary.ttl_or_hop_limit == rtcp_xr::TtlOrHopLimit::Ipv6HopLimit);
    CHECK(summary.lost_packets == 11U);
    CHECK(summary.dup_packets == 3U);
    CHECK(summary.min_ttl_or_hl == 54U);
    CHECK(summary.dev_ttl_or_hl == 2U);

    const auto& voip =
        std::get<rtcp_xr::VoipMetricsReportBlock>(parsed.blocks[4U]);
    CHECK(voip.signal_level == -18);
    CHECK(voip.noise_level == -60);
    CHECK(voip.jb_abs_max == 200U);
    CHECK(voip.gmin == 16U);

    const auto& unknown =
        std::get<rtcp_xr::UnknownReportBlock>(parsed.blocks[5U]);
    CHECK(unknown.block_type == 200U);
    CHECK(unknown.type_specific == 0x5AU);
    CHECK(unknown.payload ==
          std::vector<uint8_t>({1U, 2U, 3U, 4U, 5U, 6U, 7U, 8U}));
}

void test_sequence_wrap_and_thinning() {
    CHECK(rtcp_xr::reported_packet_count(65530U, 14U, 0U) == 20U);
    CHECK(rtcp_xr::reported_packet_count(65530U, 14U, 2U) == 5U);
    CHECK(rtcp_xr::reported_packet_count(100U, 100U, 0U) == 0U);
    CHECK(rtcp_xr::reported_packet_count(0U, 65535U, 0U) == 65535U);
    CHECK(rtcp_xr::reported_packet_count(65531U, 3U, 2U) == 2U);

    rtcp_xr::RtcpXrPacket packet;
    packet.sender_ssrc = 1U;
    rtcp_xr::LossRleReportBlock block;
    block.ssrc = 2U;
    block.begin_seq = 65531U;
    block.end_seq = 3U;
    block.thinning = 2U;
    block.received = {false, true};
    packet.blocks.push_back(block);

    const std::vector<uint8_t> bytes = rtcp_xr::serialize_packet(packet);
    const auto parsed = rtcp_xr::parse_packet(bytes);
    CHECK(parsed.has_value());
    const auto& parsed_block =
        std::get<rtcp_xr::LossRleReportBlock>(parsed->blocks.at(0U));
    CHECK(parsed_block.begin_seq == 65531U);
    CHECK(parsed_block.end_seq == 3U);
    CHECK(parsed_block.thinning == 2U);
    CHECK(parsed_block.received == std::vector<bool>({false, true}));

    const auto built = rtcp_xr::make_loss_rle_block(
        3U, 65530U, std::vector<bool>(20U, true), 0U);
    CHECK(built.has_value());
    CHECK(built->end_seq == 14U);
    CHECK(!rtcp_xr::make_loss_rle_block(
        3U, 0U, std::vector<bool>(65536U, true), 0U).has_value());

    const auto thinned = rtcp_xr::make_duplicate_rle_block(
        4U, 65530U, std::vector<bool>(10U, false), 2U);
    CHECK(thinned.has_value());
    CHECK(thinned->end_seq == 34U);
    CHECK(rtcp_xr::reported_packet_count(
              thinned->begin_seq, thinned->end_seq, thinned->thinning) ==
          10U);
}

void test_bad_lengths_and_boundaries() {
    rtcp_xr::RtcpXrPacket packet;
    rtcp_xr::LossRleReportBlock block;
    block.ssrc = 7U;
    block.begin_seq = 100U;
    block.end_seq = 110U;
    block.received.assign(10U, true);
    packet.blocks.push_back(block);

    std::vector<uint8_t> bytes = rtcp_xr::serialize_packet(packet);
    CHECK(bytes.size() == 24U);
    CHECK(bytes[0U] == 0x80U);
    CHECK(bytes[1U] == rtcp_xr::kRtcpXrPacketType);
    CHECK(bytes[2U] == 0x00U);
    CHECK(bytes[3U] == 0x05U);

    std::vector<uint8_t> oversized_block = bytes;
    oversized_block[10U] = 0x7FU;
    oversized_block[11U] = 0xFFU;
    std::string error;
    rtcp_xr::RtcpXrPacket parsed;
    CHECK(!rtcp_xr::parse_packet(
        oversized_block, parsed, &error));
    CHECK(!error.empty());

    std::vector<uint8_t> truncated = bytes;
    truncated.pop_back();
    CHECK(!rtcp_xr::parse_packet(truncated, parsed, &error));
    CHECK(!error.empty());

    std::vector<uint8_t> short_packet_header = bytes;
    short_packet_header[2U] = 0x00U;
    short_packet_header[3U] = 0x04U;
    CHECK(!rtcp_xr::parse_packet(
        short_packet_header, parsed, &error));
    CHECK(!error.empty());

    std::vector<uint8_t> wrong_type = bytes;
    wrong_type[1U] = 200U;
    CHECK(!rtcp_xr::parse_packet(wrong_type, parsed, &error));
    CHECK(!error.empty());

    std::vector<uint8_t> padded = bytes;
    padded.insert(padded.end(), 4U, 0U);
    padded[0U] = static_cast<uint8_t>(padded[0U] | 0x20U);
    padded[2U] = 0x00U;
    padded[3U] = 0x06U;
    padded.back() = 4U;
    CHECK(rtcp_xr::parse_packet(padded, parsed, &error));
    CHECK(parsed.sender_ssrc == 0U);
    CHECK(parsed.blocks.size() == 1U);
}

std::vector<rtcp_xr::PacketStatus> rfc_burst_pattern() {
    const std::string pattern =
        "11110111111111111111111X111X1011110111111111111111111X111111111";
    std::vector<rtcp_xr::PacketStatus> statuses;
    statuses.reserve(pattern.size());
    for (const char symbol : pattern) {
        if (symbol == '0') {
            statuses.push_back(rtcp_xr::PacketStatus::Lost);
        } else if (symbol == 'X') {
            statuses.push_back(rtcp_xr::PacketStatus::Discarded);
        } else {
            statuses.push_back(rtcp_xr::PacketStatus::Received);
        }
    }
    return statuses;
}

void test_burst_gap_analyzer() {
    const std::vector<rtcp_xr::PacketStatus> pattern = rfc_burst_pattern();
    const rtcp_xr::BurstGapMetrics metrics =
        rtcp_xr::analyze_burst_gap(pattern, 16U, 10.0);
    CHECK(metrics.packets_expected == 63U);
    CHECK(metrics.packets_lost == 3U);
    CHECK(metrics.packets_discarded == 3U);
    CHECK(metrics.burst_count == 1U);
    CHECK(metrics.burst_packets == 12U);
    CHECK(metrics.burst_density == 85U);
    CHECK(metrics.gap_density == 10U);
    CHECK(metrics.burst_duration == 120U);
    CHECK(metrics.gap_count == 2U);
    CHECK(metrics.gap_duration == 255U);

    const rtcp_xr::BurstGapMetrics all_received =
        rtcp_xr::analyze_burst_gap(
            std::vector<rtcp_xr::PacketStatus>(
                100U, rtcp_xr::PacketStatus::Received),
            16U, 10.0);
    CHECK(all_received.burst_count == 0U);
    CHECK(all_received.burst_density == 0U);
    CHECK(all_received.gap_density == 0U);
    CHECK(all_received.burst_duration == 0U);
    CHECK(all_received.gap_duration == 1000U);

    const rtcp_xr::BurstGapMetrics all_lost =
        rtcp_xr::analyze_burst_gap(
            std::vector<rtcp_xr::PacketStatus>(
                50U, rtcp_xr::PacketStatus::Lost),
            16U, 10.0);
    CHECK(all_lost.burst_count == 1U);
    CHECK(all_lost.burst_packets == 50U);
    CHECK(all_lost.burst_density == 255U);
    CHECK(all_lost.gap_density == 0U);
    CHECK(all_lost.burst_duration == 500U);
    CHECK(all_lost.gap_duration == 0U);

    std::vector<rtcp_xr::PacketStatus> split = {
        rtcp_xr::PacketStatus::Lost,
        rtcp_xr::PacketStatus::Lost};
    split.insert(split.end(), 16U, rtcp_xr::PacketStatus::Received);
    split.push_back(rtcp_xr::PacketStatus::Lost);
    split.push_back(rtcp_xr::PacketStatus::Lost);
    const rtcp_xr::BurstGapMetrics split_metrics =
        rtcp_xr::analyze_burst_gap(split, 16U, 10.0);
    CHECK(split_metrics.burst_count == 2U);
    CHECK(split_metrics.burst_packets == 4U);
    CHECK(split_metrics.gap_packets == 16U);
    CHECK(split_metrics.burst_density == 255U);
    CHECK(split_metrics.gap_density == 0U);
    CHECK(split_metrics.gap_duration == 160U);

    std::vector<rtcp_xr::PacketStatus> joined = {
        rtcp_xr::PacketStatus::Lost,
        rtcp_xr::PacketStatus::Lost};
    joined.insert(joined.end(), 15U, rtcp_xr::PacketStatus::Received);
    joined.push_back(rtcp_xr::PacketStatus::Lost);
    joined.push_back(rtcp_xr::PacketStatus::Lost);
    const rtcp_xr::BurstGapMetrics joined_metrics =
        rtcp_xr::analyze_burst_gap(joined, 16U, 10.0);
    CHECK(joined_metrics.burst_count == 1U);
    CHECK(joined_metrics.burst_packets == 19U);
    CHECK(joined_metrics.burst_density == 53U);

    std::vector<rtcp_xr::PacketStatus> isolated = {
        rtcp_xr::PacketStatus::Lost};
    isolated.insert(isolated.end(), 20U, rtcp_xr::PacketStatus::Received);
    const rtcp_xr::BurstGapMetrics isolated_metrics =
        rtcp_xr::analyze_burst_gap(isolated, 16U, 10.0);
    CHECK(isolated_metrics.burst_count == 0U);
    CHECK(isolated_metrics.gap_packets == 21U);
    CHECK(isolated_metrics.gap_density == 12U);
}

void test_report_window_switching() {
    rtcp_xr::GminBurstGapAnalyzer analyzer(16U, 10.0);
    analyzer.begin_window(0.0);
    analyzer.on_packet(rtcp_xr::PacketStatus::Lost);
    analyzer.on_packet(rtcp_xr::PacketStatus::Lost);
    analyzer.on_packet(rtcp_xr::PacketStatus::Received);
    analyzer.on_packet(rtcp_xr::PacketStatus::Received);
    analyzer.on_packet(rtcp_xr::PacketStatus::Received);
    const rtcp_xr::BurstGapMetrics first =
        analyzer.finish_window(50.0);
    CHECK(first.burst_count == 1U);
    CHECK(first.burst_duration == 20U);
    CHECK(first.gap_duration == 30U);

    analyzer.on_packet(rtcp_xr::PacketStatus::Received, 50.0);
    analyzer.on_packet(rtcp_xr::PacketStatus::Lost, 60.0);
    analyzer.on_packet(rtcp_xr::PacketStatus::Lost, 70.0);
    const rtcp_xr::BurstGapMetrics second =
        analyzer.finish_window(80.0);
    CHECK(second.packets_expected == 3U);
    CHECK(second.burst_count == 1U);
    CHECK(second.gap_packets == 1U);
    CHECK(second.burst_density == 255U);

    rtcp_xr::VoipMetricsReportBlock voip;
    analyzer.begin_window(80.0);
    analyzer.on_packet(rtcp_xr::PacketStatus::Lost, 80.0);
    analyzer.on_packet(rtcp_xr::PacketStatus::Lost, 90.0);
    analyzer.fill_voip_metrics(voip);
    CHECK(voip.gmin == 16U);
    CHECK(voip.burst_density == 255U);
    CHECK(voip.loss_rate == 255U);
}

}  // namespace

int main() {
    test_rle_codec();
    test_rle_decode_rejects_malformed_chunks();
    test_packet_round_trip_and_all_blocks();
    test_sequence_wrap_and_thinning();
    test_bad_lengths_and_boundaries();
    test_burst_gap_analyzer();
    test_report_window_switching();

    if (failures != 0) {
        std::cerr << failures << " test check(s) failed\n";
        return 1;
    }
    std::cout << "all tests passed\n";
    return 0;
}
