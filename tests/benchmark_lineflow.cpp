#include "lineflow/encoder.hpp"
#include "lineflow/lineflow.hpp"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cstdint>
#include <iomanip>
#include <iostream>
#include <limits>
#include <span>
#include <string>
#include <vector>

namespace {

using Bytes = std::vector<std::byte>;
using lineflow::DecodeOptions;
using lineflow::DecodeReport;
using lineflow::ErrorCode;
using lineflow::LineStreamWriter;
using lineflow::LineTable;
using lineflow::StreamDecoder;

double elapsed_milliseconds(std::chrono::steady_clock::time_point start,
                            std::chrono::steady_clock::time_point stop) {
    const auto nanoseconds =
        std::chrono::duration_cast<std::chrono::nanoseconds>(stop - start).count();
    return static_cast<double>(nanoseconds) / 1'000'000.0;
}

Bytes build_million_style_stream(uint64_t row_count) {
    LineStreamWriter writer;
    writer.write_header(8, 1, 0, 10, 1);
    for (uint64_t index = 0; index < row_count; ++index) {
        if (!writer.emit_special(1, 1)) {
            std::cerr << "failed to encode benchmark row " << index << '\n';
            std::exit(2);
        }
    }
    writer.end_sequence();
    return writer.take();
}

void report_decode_result(const std::string& label, const DecodeReport& report,
                          double milliseconds, uint64_t row_count) {
    const double rows_per_second = row_count == 0 ? 0.0
                                                   : static_cast<double>(row_count) /
                                                         (milliseconds / 1'000.0);
    std::cout << std::fixed << std::setprecision(3) << label
              << " code=" << static_cast<int>(report.code)
              << " rows=" << report.rows
              << " steps=" << report.steps
              << " ms=" << milliseconds
              << " rows/s=" << static_cast<uint64_t>(rows_per_second) << '\n';
}

void benchmark_one_shot(const Bytes& input, uint64_t row_count, int iterations) {
    DecodeOptions options;
    options.limits.max_steps = 100'000'000U;
    options.limits.max_memory_bytes = 256ULL * 1024ULL * 1024ULL;

    double best = std::numeric_limits<double>::infinity();
    DecodeReport last;
    for (int iteration = 0; iteration < iterations; ++iteration) {
        LineTable table(options.limits.max_memory_bytes);
        const auto start = std::chrono::steady_clock::now();
        last = lineflow::decode_line_table(input, table, options);
        const auto stop = std::chrono::steady_clock::now();
        const double milliseconds = elapsed_milliseconds(start, stop);
        best = std::min(best, milliseconds);
        if (!last.ok()) {
            std::cerr << "benchmark decode failed: " << last.message << '\n';
            std::exit(1);
        }
        if (last.rows != row_count) {
            std::cerr << "benchmark row mismatch: " << last.rows << '\n';
            std::exit(1);
        }
    }
    report_decode_result("one-shot-best", last, best, row_count);
}

void benchmark_streaming(const Bytes& input, uint64_t row_count) {
    DecodeOptions options;
    options.limits.max_steps = 100'000'000U;
    options.limits.max_memory_bytes = 256ULL * 1024ULL * 1024ULL;
    LineTable table(options.limits.max_memory_bytes);
    StreamDecoder decoder(table, options);

    const size_t chunk_size = 64U * 1024U;
    const auto start = std::chrono::steady_clock::now();
    for (size_t offset = 0; offset < input.size(); offset += chunk_size) {
        const size_t length = std::min(chunk_size, input.size() - offset);
        const std::span<const std::byte> chunk(input.data() + offset, length);
        const DecodeReport feed = decoder.feed(chunk);
        if (!feed.ok()) {
            std::cerr << "streaming benchmark feed failed: " << feed.message << '\n';
            std::exit(1);
        }
    }
    const DecodeReport report = decoder.finish();
    const auto stop = std::chrono::steady_clock::now();
    if (!report.ok() || report.rows != row_count) {
        std::cerr << "streaming benchmark failed: " << report.message
                  << " rows=" << report.rows << '\n';
        std::exit(1);
    }
    report_decode_result("stream-64KiB", report, elapsed_milliseconds(start, stop), row_count);
}

void benchmark_malicious_rejection() {
    Bytes long_leb;
    {
        LineStreamWriter writer;
        writer.write_header();
        writer.emit_byte(2);
        long_leb = writer.take();
    }
    long_leb.insert(long_leb.end(), static_cast<size_t>(1'000'000),
                    static_cast<std::byte>(0x80U));
    long_leb.push_back(static_cast<std::byte>(0x00U));

    LineTable table(1024U * 1024U);
    DecodeOptions options;
    options.limits.max_steps = 10'000U;
    options.limits.max_memory_bytes = 1024U * 1024U;
    const auto start = std::chrono::steady_clock::now();
    const DecodeReport report = lineflow::decode_line_table(long_leb, table, options);
    const auto stop = std::chrono::steady_clock::now();
    if (report.code != ErrorCode::MalformedLeb128) {
        std::cerr << "long LEB attack was not rejected as MalformedLeb128: "
                  << static_cast<int>(report.code) << ' ' << report.message << '\n';
        std::exit(1);
    }
    report_decode_result("reject-1MiB-long-leb", report,
                         elapsed_milliseconds(start, stop), 0);
}

void benchmark_quota_rejection(const Bytes& million_stream) {
    DecodeOptions step_options;
    step_options.limits.max_steps = 1'000U;
    step_options.limits.max_memory_bytes = 256ULL * 1024ULL * 1024ULL;
    LineTable step_table(step_options.limits.max_memory_bytes);
    auto start = std::chrono::steady_clock::now();
    DecodeReport step_report =
        lineflow::decode_line_table(million_stream, step_table, step_options);
    auto stop = std::chrono::steady_clock::now();
    if (step_report.code != ErrorCode::StepQuotaExceeded) {
        std::cerr << "step quota benchmark did not trip\n";
        std::exit(1);
    }
    report_decode_result("step-quota-1000", step_report,
                         elapsed_milliseconds(start, stop), 0);

    DecodeOptions memory_options;
    memory_options.limits.max_steps = 100'000'000U;
    memory_options.limits.max_memory_bytes = 1ULL * 1024ULL * 1024ULL;
    LineTable memory_table(memory_options.limits.max_memory_bytes);
    start = std::chrono::steady_clock::now();
    DecodeReport memory_report =
        lineflow::decode_line_table(million_stream, memory_table, memory_options);
    stop = std::chrono::steady_clock::now();
    if (memory_report.code != ErrorCode::MemoryQuotaExceeded) {
        std::cerr << "memory quota benchmark did not trip\n";
        std::exit(1);
    }
    report_decode_result("memory-quota-1MiB", memory_report,
                         elapsed_milliseconds(start, stop), 0);
}

}  // namespace

int main(int argc, char** argv) {
    const bool quick = argc > 1 && std::string(argv[1]) == "--quick";
    const uint64_t row_count = quick ? 100'000U : 1'000'000U;
    const int iterations = quick ? 1 : 5;

    const Bytes stream = build_million_style_stream(row_count);
    std::cout << "benchmark stream bytes=" << stream.size() << " rows=" << row_count << '\n';

    benchmark_one_shot(stream, row_count, iterations);
    benchmark_streaming(stream, row_count);
    benchmark_malicious_rejection();
    if (!quick) {
        benchmark_quota_rejection(stream);
    }

    std::cout << "LineFlow benchmark completed successfully\n";
    return 0;
}
