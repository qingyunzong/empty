#include "evtx_guard/evtx_guard.hpp"

#include <cstdlib>
#include <cstdint>
#include <iostream>
#include <string>
#include <vector>

namespace {

class CliListener : public evtx_guard::VerificationListener {
public:
    explicit CliListener(bool verbose) : verbose_(verbose) {}

    void on_issue(const evtx_guard::Issue& issue) override {
        std::cout << "[" << evtx_guard::code_name(issue.code) << "] "
                  << issue.message << " (file_offset=0x" << std::hex
                  << issue.file_offset << " chunk=" << std::dec
                  << issue.chunk_index << " record=" << issue.record_index
                  << ")\n";
    }

    void on_chunk(const evtx_guard::ChunkReport& chunk) override {
        if (!verbose_) {
            return;
        }
        std::cout << "chunk #" << chunk.index << " offset=0x" << std::hex
                  << chunk.file_offset << " magic=" << std::boolalpha
                  << chunk.magic_valid << " header_crc="
                  << chunk.header_crc_valid << " (" << std::dec
                  << chunk.stored_header_crc << '/'
                  << chunk.computed_header_crc << ") data_crc="
                  << chunk.data_crc_valid << " records=" << chunk.record_count
                  << " lengths=" << chunk.lengths_consistent << '\n';
    }

private:
    bool verbose_;
};

void print_usage(const char* program) {
    std::cerr << "Usage: " << program
              << " [options] <evtx-file> [evtx-file...]\n"
                 "Options:\n"
                 "  --verbose                 Print per-chunk verification details\n"
                 "  --no-file-crc             Skip file header CRC32\n"
                 "  --no-chunk-header-crc     Skip chunk header CRC32\n"
                 "  --no-chunk-data-crc       Skip event records CRC32\n"
                 "  --no-record-lengths       Skip head/tail length comparison\n"
                 "  --no-binxml               Skip BinXML template graph checks\n"
                 "  --max-depth N             Maximum template nesting depth\n"
                 "  --max-templates N         Maximum distinct template nodes\n"
                 "  --max-issues N            Maximum retained issues per report\n"
                 "  --help                    Show this help\n";
}

} // namespace

int main(int argc, char** argv) {
    evtx_guard::Options options;
    std::vector<std::string> paths;
    bool verbose = false;

    for (int i = 1; i < argc; ++i) {
        const std::string argument = argv[i];
        auto require_value = [&](const std::string& name) -> std::string {
            if (i + 1 >= argc) {
                std::cerr << "Missing value for " << name << '\n';
                std::exit(2);
            }
            return argv[++i];
        };

        if (argument == "--help" || argument == "-h") {
            print_usage(argv[0]);
            return 0;
        } else if (argument == "--verbose") {
            verbose = true;
        } else if (argument == "--no-file-crc") {
            options.verify_file_crc = false;
        } else if (argument == "--no-chunk-header-crc") {
            options.verify_chunk_header_crc = false;
        } else if (argument == "--no-chunk-data-crc") {
            options.verify_chunk_data_crc = false;
        } else if (argument == "--no-record-lengths") {
            options.verify_record_lengths = false;
        } else if (argument == "--no-binxml") {
            options.verify_binxml_templates = false;
        } else if (argument == "--max-depth") {
            options.max_binxml_depth =
                static_cast<std::uint32_t>(std::stoul(require_value(argument)));
        } else if (argument == "--max-templates") {
            options.max_template_nodes =
                static_cast<std::uint32_t>(std::stoul(require_value(argument)));
        } else if (argument == "--max-issues") {
            options.max_issues =
                static_cast<std::uint32_t>(std::stoul(require_value(argument)));
        } else if (!argument.empty() && argument[0] == '-') {
            std::cerr << "Unknown option: " << argument << '\n';
            print_usage(argv[0]);
            return 2;
        } else {
            paths.push_back(argument);
        }
    }

    if (paths.empty()) {
        print_usage(argv[0]);
        return 2;
    }

    int exit_code = 0;
    for (const std::string& path : paths) {
        CliListener listener(verbose);
        const evtx_guard::VerificationReport report =
            evtx_guard::verify_file(std::filesystem::path(path), options,
                                    &listener);

        std::cout << path << ": " << (report.ok ? "PASS" : "FAIL")
                  << " bytes=" << report.input_bytes
                  << " chunks=" << report.chunk_count
                  << " records=" << report.records
                  << " template_refs=" << report.template_references
                  << " errors=" << report.errors
                  << " warnings=" << report.warnings;
        if (report.issues_truncated) {
            std::cout << " issue_report_truncated=yes";
        }
        std::cout << '\n';

        if (!report.ok) {
            exit_code = 2;
        }
    }
    return exit_code;
}
