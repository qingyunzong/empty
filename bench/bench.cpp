#include "evtx_fixture.hpp"
#include "evtx_guard/evtx_guard.hpp"

#include <chrono>
#include <cstdint>
#include <fstream>
#include <iostream>
#include <string>

namespace {

struct BenchConfig {
    std::uint32_t chunks = 1024;
    std::uint32_t records_per_chunk = 128;
    std::uint32_t iterations = 3;
    std::string output_path;
    bool stream_file = false;
};

evtx_guard_test::EvtxFileBuilder build_benchmark_file(
        const BenchConfig& config) {
    evtx_guard_test::EvtxFileBuilder file(config.chunks);
    constexpr std::uint32_t template_offset = 0xF000U;

    for (std::uint32_t chunk_index = 0; chunk_index < config.chunks;
         ++chunk_index) {
        evtx_guard_test::ChunkBuilder chunk;
        chunk.add_template(template_offset, 1001U,
                           chunk.template_skeleton({}));
        chunk.set_template_table_entry(0, template_offset);
        for (std::uint32_t record_index = 0;
             record_index < config.records_per_chunk; ++record_index) {
            const evtx_guard_test::Bytes payload =
                chunk.instance_payload(template_offset, 1001U);
            const std::uint64_t identifier =
                1001ULL + static_cast<std::uint64_t>(chunk_index) *
                              config.records_per_chunk +
                record_index;
            chunk.add_record(payload, identifier);
        }
        chunk.finalize(evtx_guard::kChunkSize);
        file.write_chunk(chunk_index, chunk);
    }
    file.write_file_header();
    return file;
}

void print_result(const char* mode, std::uint64_t bytes, double seconds,
                  const evtx_guard::VerificationReport& report) {
    const double megabytes = static_cast<double>(bytes) / 1'000'000.0;
    const double mebibytes = static_cast<double>(bytes) / (1024.0 * 1024.0);
    std::cout << mode << ": " << megabytes / seconds << " MB/s ("
              << mebibytes / seconds << " MiB/s), " << seconds * 1000.0
              << " ms, ok=" << report.ok << " chunks=" << report.chunk_count
              << " records=" << report.records
              << " errors=" << report.errors << '\n';
}

} // namespace

int main(int argc, char** argv) {
    BenchConfig config;
    for (int i = 1; i < argc; ++i) {
        const std::string argument = argv[i];
        if (argument == "--chunks" && i + 1 < argc) {
            config.chunks = static_cast<std::uint32_t>(std::stoul(argv[++i]));
        } else if (argument == "--records" && i + 1 < argc) {
            config.records_per_chunk =
                static_cast<std::uint32_t>(std::stoul(argv[++i]));
        } else if (argument == "--iterations" && i + 1 < argc) {
            config.iterations =
                static_cast<std::uint32_t>(std::stoul(argv[++i]));
        } else if (argument == "--output" && i + 1 < argc) {
            config.output_path = argv[++i];
        } else if (argument == "--stream") {
            config.stream_file = true;
        } else if (argument == "--help" || argument == "-h") {
            std::cout << "Usage: evtx_guard_bench [--chunks N] "
                         "[--records N] [--iterations N] [--output PATH] "
                         "[--stream]\n";
            return 0;
        } else {
            std::cerr << "Unknown argument: " << argument << '\n';
            return 2;
        }
    }

    std::cout << "Generating " << config.chunks << " chunks with "
              << config.records_per_chunk << " records each...\n";
    evtx_guard_test::EvtxFileBuilder file = build_benchmark_file(config);
    const std::uint64_t bytes = file.bytes().size();
    std::cout << "Fixture size: " << bytes << " bytes\n";

    if (!config.output_path.empty()) {
        std::ofstream output(config.output_path,
                             std::ios::binary | std::ios::trunc);
        output.write(reinterpret_cast<const char*>(file.bytes().data()),
                     static_cast<std::streamsize>(file.bytes().size()));
        std::cout << "Wrote fixture to " << config.output_path << '\n';
    }

    evtx_guard::Options options;
    for (std::uint32_t iteration = 0; iteration < config.iterations;
         ++iteration) {
        const auto start = std::chrono::steady_clock::now();
        evtx_guard::VerificationReport report;
        if (config.stream_file && !config.output_path.empty()) {
            report = evtx_guard::verify_file(config.output_path, options);
        } else {
            report = evtx_guard::verify_buffer(file.span(), options);
        }
        const auto end = std::chrono::steady_clock::now();
        const double seconds =
            std::chrono::duration<double>(end - start).count();
        print_result(config.stream_file ? "stream" : "buffer", bytes, seconds,
                     report);
        if (!report.ok) {
            for (const evtx_guard::Issue& issue : report.issues) {
                std::cerr << evtx_guard::code_name(issue.code) << ": "
                          << issue.message << '\n';
            }
            return 1;
        }
    }
    return 0;
}
