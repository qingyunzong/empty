#include "sparse_verify/sparse_verify.hpp"

#include <cerrno>
#include <fcntl.h>
#include <stdexcept>
#include <sys/stat.h>
#include <unistd.h>

namespace sparse_verify {

struct FileReader::Impl {
    int fd = -1;
    std::uint64_t file_size = 0;
};

FileReader::FileReader(const char* path) : impl_(std::make_unique<Impl>()) {
    const int fd = ::open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        throw std::runtime_error("failed to open sparse image");
    }
    struct stat st {};
    if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        const int saved = errno;
        ::close(fd);
        (void)saved;
        throw std::runtime_error("sparse image path is not a regular file");
    }
    if (st.st_size < 0) {
        ::close(fd);
        throw std::runtime_error("sparse image has invalid size");
    }
    impl_->fd = fd;
    impl_->file_size = static_cast<std::uint64_t>(st.st_size);
}

FileReader::~FileReader() {
    if (impl_ && impl_->fd >= 0) {
        ::close(impl_->fd);
    }
}

std::uint64_t FileReader::size() const {
    return impl_->file_size;
}

bool FileReader::read_at(std::uint64_t offset, std::span<std::byte> dst) {
    if (offset > impl_->file_size ||
        static_cast<std::uint64_t>(dst.size()) >
            impl_->file_size - offset) {
        return false;
    }
    std::size_t done = 0;
    while (done < dst.size()) {
        const ssize_t n = ::pread(
            impl_->fd, dst.data() + done, dst.size() - done,
            static_cast<off_t>(offset + static_cast<std::uint64_t>(done)));
        if (n > 0) {
            done += static_cast<std::size_t>(n);
            continue;
        }
        if (n == 0) {
            return false;
        }
        if (errno != EINTR) {
            return false;
        }
    }
    return true;
}

}  // namespace sparse_verify
