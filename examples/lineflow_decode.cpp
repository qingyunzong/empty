#include "lineflow/lineflow.hpp"

#include <cstddef>
#include <cstdlib>
#include <cstdint>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <span>
#include <string>
#include <vector>

namespace {

using lineflow::DecodeOptions;
using lineflow::DecodeReport;
using lineflow::LineRow;
using lineflow::LineSink;
using lineflow::LineTable;
using lineflow::StreamDecoder;

class CsvSink final : public LineSink {
public:
    explicit CsvSink(std::ostream& output) : output_(output) {}

    bool on_row(const LineRow& row) override {
        output_ << row.address << ',' << row.line << ',' << row.file << ',' << row.column
                << ',' << row.flags << '\n';
        return static_cast<bool>(output_);
    }

private:
    std::ostream& output_;
};

void print_usage(const char* program) {
    std::cerr << "Usage: " << program << " <lineflow-stream> [options]\n"
              << "Options:\n"
              << "  --chunk <bytes>       Streaming read chunk size (default 65536)\n"
              << "  --max-steps <n>       State-machine step quota\n"
              << "  --max-memory-mib <n>  Output table memory quota in MiB\n"
              << "  --lenient             Allow EOF without end_sequence\n"
              << "  --summary             Collect a table and print only a report\n"
              << "  --help                Show this help\n";
}

uint64_t parse_uint64(const std::string& text, const char* option) {
    try {
        size_t consumed = 0;
        const unsigned long long value = std::stoull(text, &consumed);
        if (consumed != text.size()) {
            throw std::invalid_argument("trailing characters");
        }
        return static_cast<uint64_t>(value);
    } catch (const std::exception& error) {
        std::cerr << "Invalid value for " << option << ": " << error.what() << '\n';
        std::exit(2);
    }
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        print_usage(argv[0]);
        return 2;
    }

    std::string input_path = argv[1];
    if (input_path == "--help" || input_path == "-h") {
        print_usage(argv[0]);
        return 0;
    }

    DecodeOptions options;
    size_t chunk_size = 64U * 1024U;
    bool summary_only = false;

    for (int index = 2; index < argc; ++index) {
        const std::string argument = argv[index];
        if (argument == "--chunk" && index + 1 < argc) {
            chunk_size = static_cast<size_t>(parse_uint64(argv[++index], "--chunk"));
            if (chunk_size == 0) {
                std::cerr << "--chunk must be nonzero\n";
                return 2;
            }
        } else if (argument == "--max-steps" && index + 1 < argc) {
            options.limits.max_steps = parse_uint64(argv[++index], "--max-steps");
        } else if (argument == "--max-memory-mib" && index + 1 < argc) {
            const uint64_t mib = parse_uint64(argv[++index], "--max-memory-mib");
            options.limits.max_memory_bytes = mib * 1024ULL * 1024ULL;
        } else if (argument == "--lenient") {
            options.require_terminator = false;
        } else if (argument == "--summary") {
            summary_only = true;
        } else {
            std::cerr << "Unknown or incomplete option: " << argument << '\n';
            print_usage(argv[0]);
            return 2;
        }
    }

    std::ifstream input(input_path, std::ios::binary);
    if (!input.is_open()) {
        std::cerr << "Cannot open input file: " << input_path << '\n';
        return 2;
    }

    CsvSink csv_sink(std::cout);
    LineTable table(options.limits.max_memory_bytes);
    LineSink& sink = summary_only ? static_cast<LineSink&>(table)
                                  : static_cast<LineSink&>(csv_sink);
    StreamDecoder decoder(sink, options);

    std::vector<std::byte> buffer(chunk_size);
    while (input.good()) {
        input.read(reinterpret_cast<char*>(buffer.data()),
                   static_cast<std::streamsize>(chunk_size));
        const std::streamsize read_count = input.gcount();
        if (read_count <= 0) {
            break;
        }
        const std::span<const std::byte> chunk(
            buffer.data(), static_cast<size_t>(read_count));
        const DecodeReport report = decoder.feed(chunk);
        if (!report.ok()) {
            std::cerr << "Decode failed at byte " << report.bytes_consumed << ": "
                      << lineflow::error_code_name(report.code) << " - " << report.message
                      << '\n';
            return 1;
        }
    }

    if (input.bad()) {
        std::cerr << "I/O error while reading " << input_path << '\n';
        return 2;
    }

    const DecodeReport report = decoder.finish();
    if (!report.ok()) {
        std::cerr << "Decode failed: " << lineflow::error_code_name(report.code)
                  << " - " << report.message << '\n';
        return 1;
    }

    std::cerr << "LineFlow report: rows=" << report.rows << " steps=" << report.steps
              << " end_sequences=" << report.end_sequences
              << " bytes=" << report.bytes_consumed;
    if (summary_only) {
        std::cerr << " table_logical_bytes=" << table.logical_memory_bytes()
                  << " table_capacity_bytes=" << table.allocated_memory_bytes();
    }
    std::cerr << '\n';
    return 0;
}
