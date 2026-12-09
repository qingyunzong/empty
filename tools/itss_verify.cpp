#include "itss/itss_verifier.hpp"

#include <iostream>
#include <string>
#include <string_view>

namespace {

void print_usage(std::ostream& output) {
    output << "Usage: itss_verify [--json] [--help] FILE [FILE...]\n"
              "Read-only ITSF/ITSP container verifier. Exits 0 when every input is valid,\n"
              "1 when a container is rejected, and 2 for usage errors.\n";
}

std::string json_escape(std::string_view value) {
    std::string result;
    result.reserve(value.size() + 8);
    for (char ch : value) {
        const auto byte = static_cast<unsigned char>(ch);
        switch (byte) {
            case '"': result += "\\\""; break;
            case '\\': result += "\\\\"; break;
            case '\b': result += "\\b"; break;
            case '\f': result += "\\f"; break;
            case '\n': result += "\\n"; break;
            case '\r': result += "\\r"; break;
            case '\t': result += "\\t"; break;
            default:
                if (byte < 0x20) {
                    static const char hex[] = "0123456789abcdef";
                    result += "\\u00";
                    result.push_back(hex[byte >> 4]);
                    result.push_back(hex[byte & 0x0F]);
                } else {
                    result.push_back(ch);
                }
        }
    }
    return result;
}

void print_json(const std::filesystem::path& path, const itss::Report& report) {
    std::cout << "{\"path\":\"" << json_escape(path.string()) << "\",\"valid\":"
              << (report.valid ? "true" : "false") << ",\"entries\":" << report.entry_count
              << ",\"blocks\":" << report.blocks.size()
              << ",\"reset_tables\":" << report.reset_tables.size() << ",\"issues\":[";
    for (std::size_t index = 0; index < report.issues.size(); ++index) {
        const itss::Issue& issue = report.issues[index];
        if (index != 0) {
            std::cout << ',';
        }
        std::cout << "{\"code\":\"" << itss::error_code_name(issue.code)
                  << "\",\"offset\":" << issue.offset << ",\"value\":" << issue.value
                  << ",\"message\":\"" << json_escape(issue.message) << "\"}";
    }
    std::cout << "]}\n";
}

} // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        print_usage(std::cerr);
        return 2;
    }

    bool json_output = false;
    int rejected = 0;
    int processed = 0;

    for (int index = 1; index < argc; ++index) {
        const std::string argument = argv[index];
        if (argument == "--help" || argument == "-h") {
            print_usage(std::cout);
            return 0;
        }
        if (argument == "--json") {
            json_output = true;
            continue;
        }
        if (argument.rfind('-', 0) == 0) {
            std::cerr << "Unknown option: " << argument << '\n';
            print_usage(std::cerr);
            return 2;
        }

        const std::filesystem::path path(argument);
        const itss::Report report = itss::verify_file(path);
        ++processed;

        if (json_output) {
            print_json(path, report);
        } else if (report.valid) {
            std::cout << "OK " << argument
                      << " entries=" << report.entry_count
                      << " blocks=" << report.blocks.size()
                      << " reset_tables=" << report.reset_tables.size() << '\n';
        } else {
            ++rejected;
            std::cerr << "INVALID " << argument << ": " << report.diagnostic() << '\n';
        }

        if (!report.valid && !json_output) {
            for (std::size_t issue_index = 1; issue_index < report.issues.size(); ++issue_index) {
                const itss::Issue& issue = report.issues[issue_index];
                std::cerr << "  also: " << itss::error_code_name(issue.code)
                          << " at 0x" << issue.offset << '\n';
            }
        }
    }

    if (processed == 0) {
        print_usage(std::cerr);
        return 2;
    }
    return rejected == 0 ? 0 : 1;
}
