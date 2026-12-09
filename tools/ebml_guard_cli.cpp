#include "ebml_guard/ebml_guard.hpp"

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <cstdint>
#include <iostream>
#include <string>

namespace {

struct ReadOnlyMapping {
    void* address = nullptr;
    std::size_t size = 0;
    int fd = -1;

    ~ReadOnlyMapping() {
        if (address != nullptr && address != MAP_FAILED) {
            ::munmap(address, size);
        }
        if (fd >= 0) {
            ::close(fd);
        }
    }

    bool map(const char* path, std::string& error) {
        fd = ::open(path, O_RDONLY | O_CLOEXEC);
        if (fd < 0) {
            error = std::string("open failed: ") + ::strerror(errno);
            return false;
        }

        struct stat status {};
        if (::fstat(fd, &status) != 0) {
            error = std::string("fstat failed: ") + ::strerror(errno);
            return false;
        }
        if (!S_ISREG(status.st_mode) || status.st_size <= 0) {
            size = 0;
            address = nullptr;
            return true;
        }

        size = static_cast<std::size_t>(status.st_size);
        address = ::mmap(nullptr, size, PROT_READ, MAP_PRIVATE, fd, 0);
        if (address == MAP_FAILED) {
            address = nullptr;
            error = std::string("mmap failed: ") + ::strerror(errno);
            return false;
        }
        return true;
    }
};

void print_usage(const char* program) {
    std::cout
        << "Usage: " << program
        << " <file> [--generic|--matroska] [--max-depth N]\n"
        << "       [--max-id-bytes N] [--max-size-bytes N]\n"
        << "       [--max-seek-heads N]\n";
}

bool parse_u32(const char* text, std::uint32_t& value) {
    if (text == nullptr || text[0] == '\0') {
        return false;
    }
    char* end = nullptr;
    unsigned long parsed = ::strtoul(text, &end, 10);
    if (*end != '\0' || parsed > UINT32_MAX) {
        return false;
    }
    value = static_cast<std::uint32_t>(parsed);
    return true;
}

} // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        print_usage(argv[0]);
        return 2;
    }
    if (std::string(argv[1]) == "--help" ||
        std::string(argv[1]) == "-h") {
        print_usage(argv[0]);
        return 0;
    }

    ebmlguard::Limits limits;
    for (int i = 2; i < argc; ++i) {
        const std::string argument = argv[i];
        auto require_value = [&](std::uint32_t& destination) -> bool {
            if (i + 1 >= argc || !parse_u32(argv[++i], destination)) {
                std::cerr << "Invalid or missing value for " << argument
                          << '\n';
                return false;
            }
            return true;
        };

        if (argument == "--generic") {
            limits.profile = ebmlguard::Profile::GenericEbml;
        } else if (argument == "--matroska") {
            limits.profile = ebmlguard::Profile::MatroskaSkeleton;
        } else if (argument == "--max-depth") {
            if (!require_value(limits.max_depth)) return 2;
        } else if (argument == "--max-id-bytes") {
            if (!require_value(limits.max_id_vint_bytes)) return 2;
        } else if (argument == "--max-size-bytes") {
            if (!require_value(limits.max_size_vint_bytes)) return 2;
        } else if (argument == "--max-seek-heads") {
            if (!require_value(limits.max_seek_heads)) return 2;
        } else {
            std::cerr << "Unknown option: " << argument << '\n';
            print_usage(argv[0]);
            return 2;
        }
    }

    ReadOnlyMapping mapping;
    std::string error;
    if (!mapping.map(argv[1], error)) {
        std::cerr << "Cannot read " << argv[1] << ": " << error << '\n';
        return 2;
    }

    const std::span<const std::uint8_t> input(
        static_cast<const std::uint8_t*>(mapping.address), mapping.size);
    const ebmlguard::Report report = ebmlguard::validate(input, limits);

    if (report.valid) {
        std::cout << "ACCEPT " << argv[1] << " bytes="
                  << report.stats.input_bytes
                  << " headers=" << report.stats.element_headers
                  << " masters=" << report.stats.master_elements
                  << " max_depth=" << report.stats.max_depth
                  << " seek_heads=" << report.stats.seek_heads
                  << " seek_entries=" << report.stats.seek_entries << '\n';
        return 0;
    }

    std::cerr << "REJECT " << argv[1] << " code="
              << static_cast<std::uint32_t>(report.code) << " ("
              << ebmlguard::error_message(report.code) << ") offset="
              << report.offset << " depth=" << report.depth << '\n';
    return 1;
}
