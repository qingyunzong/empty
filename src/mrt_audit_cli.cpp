// SPDX-License-Identifier: MIT
//
// Read-only MRT snapshot audit CLI. The file is mapped MAP_PRIVATE/PROT_READ;
// no bytes are copied into the heap and the mapping is released on every exit
// path via RAII.
#include "mrt_audit/mrt_audit.hpp"

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cstdio>
#include <cstring>
#include <cerrno>
#include <string_view>

namespace {

class MappedFile {
public:
    bool open(const char* path) noexcept {
        fd_ = ::open(path, O_RDONLY);
        if (fd_ < 0) {
            return false;
        }
        struct stat st {};
        if (::fstat(fd_, &st) != 0) {
            return false;
        }
        size_ = static_cast<std::size_t>(st.st_size);
        if (size_ == 0) {
            data_ = nullptr;
            return true;
        }
        void* mapped = ::mmap(nullptr, size_, PROT_READ, MAP_PRIVATE, fd_, 0);
        if (mapped == MAP_FAILED) {
            data_ = nullptr;
            size_ = 0;
            return false;
        }
        data_ = static_cast<const std::uint8_t*>(mapped);
        return true;
    }

    ~MappedFile() {
        if (data_ != nullptr && size_ != 0) {
            ::munmap(const_cast<std::uint8_t*>(data_), size_);
        }
        if (fd_ >= 0) {
            ::close(fd_);
        }
    }

    MappedFile() = default;
    MappedFile(const MappedFile&) = delete;
    MappedFile& operator=(const MappedFile&) = delete;

    [[nodiscard]] const std::uint8_t* data() const noexcept { return data_; }
    [[nodiscard]] std::size_t size() const noexcept { return size_; }

private:
    int fd_ = -1;
    const std::uint8_t* data_ = nullptr;
    std::size_t size_ = 0;
};

void print_usage(const char* argv0) {
    std::fprintf(stderr,
                 "usage: %s [--strict-subtypes] [--no-deep] <file.mrt>\n"
                 "  exit 0: snapshot valid; exit 1: validation failed;\n"
                 "  exit 2: usage/IO error.\n",
                 argv0);
}

} // namespace

int main(int argc, char** argv) {
    mrt_audit::Options options;
    const char* path = nullptr;
    for (int i = 1; i < argc; ++i) {
        std::string_view arg = argv[i];
        if (arg == "--strict-subtypes") {
            options.allow_unknown_subtypes = false;
        } else if (arg == "--no-deep") {
            options.deep_attribute_checks = false;
        } else if (arg == "--help" || arg == "-h") {
            print_usage(argv[0]);
            return 2;
        } else if (!arg.empty() && arg[0] == '-') {
            std::fprintf(stderr, "unknown option: %.*s\n",
                         static_cast<int>(arg.size()), arg.data());
            print_usage(argv[0]);
            return 2;
        } else {
            path = argv[i];
        }
    }
    if (path == nullptr) {
        print_usage(argv[0]);
        return 2;
    }

    MappedFile file;
    if (!file.open(path)) {
        std::fprintf(stderr, "cannot open/read map: %s: %s\n", path,
                     std::strerror(errno));
        return 2;
    }

    const mrt_audit::Result result =
        mrt_audit::validate(file.data(), file.size(), options);

    const auto& s = result.stats;
    std::printf("file=%s bytes=%llu valid=%s\n", path,
                static_cast<unsigned long long>(s.bytes_scanned),
                result.ok() ? "true" : "false");
    std::printf(
        "records=%llu table_dump_v2=%llu peer_tables=%llu rib_entries=%llu "
        "attributes=%llu et_records=%llu unknown_subtypes=%llu\n",
        static_cast<unsigned long long>(s.records),
        static_cast<unsigned long long>(s.table_dump_v2_records),
        static_cast<unsigned long long>(s.peer_index_tables),
        static_cast<unsigned long long>(s.rib_entries),
        static_cast<unsigned long long>(s.path_attributes),
        static_cast<unsigned long long>(s.extended_timestamp_records),
        static_cast<unsigned long long>(s.unknown_subtype_records));

    if (!result.ok()) {
        std::printf("error=%s offset=%zu record_index=%llu\n",
                    mrt_audit::error_name(result.error).data(), result.offset,
                    static_cast<unsigned long long>(result.record_index));
        return 1;
    }
    return 0;
}
