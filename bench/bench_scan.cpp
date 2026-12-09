#include "ebml_guard/ebml_guard.hpp"

#include <sys/resource.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <limits>
#include <string>
#include <vector>

namespace {

using Clock = std::chrono::steady_clock;

void append_id(std::vector<std::uint8_t>& output, std::uint32_t id) {
    std::uint8_t encoded[4] = {
        static_cast<std::uint8_t>((id >> 24) & 0xFFu),
        static_cast<std::uint8_t>((id >> 16) & 0xFFu),
        static_cast<std::uint8_t>((id >> 8) & 0xFFu),
        static_cast<std::uint8_t>(id & 0xFFu),
    };
    int first = 0;
    while (first < 3 && encoded[first] == 0) {
        ++first;
    }
    output.insert(output.end(), encoded + first, encoded + 4);
}

void append_size(std::vector<std::uint8_t>& output, std::uint64_t size) {
    int width = 1;
    if (size > 0x7Full) width = 2;
    if (size > 0x3FFFull) width = 3;
    if (size > 0x1FFFFFull) width = 4;
    if (size > 0xFFFFFFFull) width = 5;
    if (size > 0x7FFFFFFFFFull) width = 6;
    if (size > 0x3FFFFFFFFFFull) width = 7;
    if (size > 0x1FFFFFFFFFFFFFull) width = 8;

    const std::uint64_t encoded = (1ULL << (7 * width)) | size;
    for (int shift = 8 * width - 8; shift >= 0; shift -= 8) {
        output.push_back(static_cast<std::uint8_t>((encoded >> shift) & 0xFFu));
    }
}

void append_uint(std::vector<std::uint8_t>& output,
                 std::uint32_t id,
                 std::uint64_t value) {
    std::uint8_t bytes[8] = {};
    int width = 1;
    if (value != 0) {
        width = 0;
        for (int i = 0; i < 8; ++i) {
            bytes[i] =
                static_cast<std::uint8_t>((value >> (8 * (7 - i))) & 0xFFu);
        }
        for (int i = 0; i < 8; ++i) {
            if (bytes[i] != 0) {
                width = 8 - i;
                break;
            }
        }
    }
    append_id(output, id);
    append_size(output, static_cast<std::uint64_t>(width));
    output.insert(output.end(), bytes + (8 - width), bytes + 8);
}

void append_string(std::vector<std::uint8_t>& output,
                   std::uint32_t id,
                   const std::string& value) {
    append_id(output, id);
    append_size(output, value.size());
    output.insert(output.end(), value.begin(), value.end());
}

std::vector<std::uint8_t> make_ebml_header() {
    std::vector<std::uint8_t> payload;
    append_uint(payload, 0x4286u, 1);
    append_uint(payload, 0x42F7u, 2);
    append_uint(payload, 0x42F2u, 4);
    append_uint(payload, 0x42F3u, 8);
    append_string(payload, 0x4282u, "matroska");
    append_uint(payload, 0x4287u, 4);
    append_uint(payload, 0x4285u, 2);

    std::vector<std::uint8_t> header;
    append_id(header, 0x1A45DFA3u);
    append_size(header, payload.size());
    header.insert(header.end(), payload.begin(), payload.end());
    return header;
}

std::vector<std::uint8_t> make_cluster_template(std::size_t frame_payload) {
    std::vector<std::uint8_t> cluster_payload;
    append_uint(cluster_payload, 0xE7u, 0);

    for (int block = 0; block < 8; ++block) {
        std::vector<std::uint8_t> block_data;
        block_data.reserve(frame_payload + 4);
        block_data.push_back(static_cast<std::uint8_t>(0x81u + block));
        block_data.push_back(0x00u);
        block_data.push_back(static_cast<std::uint8_t>(block));
        block_data.push_back(0x00u);
        block_data.resize(block_data.size() + frame_payload,
                          static_cast<std::uint8_t>(block + 0x10));

        append_id(cluster_payload, 0xA3u);
        append_size(cluster_payload, block_data.size());
        cluster_payload.insert(cluster_payload.end(), block_data.begin(),
                               block_data.end());
    }

    std::vector<std::uint8_t> cluster;
    append_id(cluster, 0x1F43B675u);
    append_size(cluster, cluster_payload.size());
    cluster.insert(cluster.end(), cluster_payload.begin(),
                   cluster_payload.end());
    return cluster;
}

double seconds_since(Clock::time_point start) {
    return std::chrono::duration<double>(Clock::now() - start).count();
}

} // namespace

int main(int argc, char** argv) {
    std::uint64_t megabytes = 64;
    bool dense = false;
    int iterations = 3;

    for (int i = 1; i < argc; ++i) {
        const std::string argument = argv[i];
        if (argument == "--mb" && i + 1 < argc) {
            megabytes = static_cast<std::uint64_t>(std::stoull(argv[++i]));
        } else if (argument == "--dense") {
            dense = true;
        } else if (argument == "--clusters") {
            dense = false;
        } else if (argument == "--iterations" && i + 1 < argc) {
            iterations = std::stoi(argv[++i]);
        } else if (argument == "--help" || argument == "-h") {
            std::cout << "Usage: bench_ebml_guard [--mb N] [--dense|--clusters]"
                         " [--iterations N]\n";
            return 0;
        } else {
            std::cerr << "Unknown argument: " << argument << '\n';
            return 2;
        }
    }

    const std::uint64_t target_bytes = megabytes * 1024ULL * 1024ULL;
    const std::vector<std::uint8_t> ebml = make_ebml_header();
    std::vector<std::uint8_t> document;
    document.reserve(static_cast<std::size_t>(target_bytes + ebml.size() + 32));
    document.insert(document.end(), ebml.begin(), ebml.end());
    append_id(document, 0x18538067u);

    std::uint64_t segment_payload_bytes = 0;
    std::vector<std::uint8_t> cluster_template;
    std::uint64_t record_count = 0;

    if (dense) {
        record_count = target_bytes / 2;
        segment_payload_bytes = record_count * 2;
        append_size(document, segment_payload_bytes);
        for (std::uint64_t i = 0; i < record_count; ++i) {
            document.push_back(0xECu);
            document.push_back(0x80u);
        }
    } else {
        cluster_template = make_cluster_template(1024);
        record_count = target_bytes / cluster_template.size();
        segment_payload_bytes = record_count * cluster_template.size();
        append_size(document, segment_payload_bytes);
        for (std::uint64_t i = 0; i < record_count; ++i) {
            document.insert(document.end(), cluster_template.begin(),
                            cluster_template.end());
        }
    }

    ebmlguard::Limits limits;
    double best_seconds = std::numeric_limits<double>::infinity();
    double total_seconds = 0.0;

    for (int iteration = 0; iteration < iterations; ++iteration) {
        const auto start = Clock::now();
        const ebmlguard::Report report = ebmlguard::validate(
            std::span<const std::uint8_t>(document), limits);
        const double elapsed = seconds_since(start);
        if (!report.valid) {
            std::cerr << "Benchmark document rejected: "
                      << ebmlguard::error_message(report.code)
                      << " offset=" << report.offset << '\n';
            return 1;
        }
        best_seconds = std::min(best_seconds, elapsed);
        total_seconds += elapsed;
        std::cout << "run=" << iteration + 1 << " seconds=" << elapsed
                  << " headers=" << report.stats.element_headers
                  << " max_depth=" << report.stats.max_depth << '\n';
    }

    const double bytes = static_cast<double>(document.size());
    const double best_mbps = bytes / best_seconds / 1'000'000.0;
    const double best_mibps = bytes / best_seconds / (1024.0 * 1024.0);
    const double average_mbps =
        bytes / (total_seconds / static_cast<double>(iterations)) / 1'000'000.0;

    struct rusage usage {};
    ::getrusage(RUSAGE_SELF, &usage);

    std::cout << "mode=" << (dense ? "dense-vint-records" : "cluster-blocks")
              << " document_bytes=" << document.size()
              << " records=" << record_count << '\n';
    std::cout << "best_seconds=" << best_seconds
              << " best_mbps=" << best_mbps
              << " best_MiB_per_s=" << best_mibps
              << " average_mbps=" << average_mbps << '\n';
    std::cout << "peak_rss_kib=" << usage.ru_maxrss
              << " target_600_mbps=" << (best_mbps >= 600.0 ? "PASS" : "FAIL")
              << '\n';
    return best_mbps >= 600.0 ? 0 : 1;
}
