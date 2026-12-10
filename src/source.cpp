#include "ubifs/ubifs.hpp"

#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <limits>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace ubifs {

bool MemorySource::read(std::uint64_t offset, std::uint32_t length, void *destination) const {
    if (destination == nullptr || offset > bytes_.size() || length > bytes_.size() - offset) {
        return false;
    }
    std::memcpy(destination, bytes_.data() + offset, length);
    return true;
}

struct FileSource::Impl {
    int fd = -1;
    std::uint64_t length = 0;

    ~Impl() {
        if (fd >= 0) {
            ::close(fd);
        }
    }
};

FileSource::FileSource(std::string_view path) : impl_(std::make_unique<Impl>()) {
    std::string owned(path);
    impl_->fd = ::open(owned.c_str(), O_RDONLY | O_CLOEXEC);
    if (impl_->fd < 0) {
        return;
    }
    struct stat st {};
    if (::fstat(impl_->fd, &st) != 0 || st.st_size < 0) {
        ::close(impl_->fd);
        impl_->fd = -1;
        return;
    }
    impl_->length = static_cast<std::uint64_t>(st.st_size);
}

FileSource::~FileSource() = default;
FileSource::FileSource(FileSource &&) noexcept = default;
FileSource &FileSource::operator=(FileSource &&) noexcept = default;

bool FileSource::is_open() const noexcept {
    return impl_ != nullptr && impl_->fd >= 0;
}

std::uint64_t FileSource::size() const noexcept {
    return impl_ != nullptr ? impl_->length : 0;
}

bool FileSource::read(std::uint64_t offset, std::uint32_t length, void *destination) const {
    if (impl_ == nullptr || impl_->fd < 0 || destination == nullptr ||
        offset > impl_->length || length > impl_->length - offset) {
        return false;
    }

    auto *out = static_cast<std::uint8_t *>(destination);
    std::uint64_t position = offset;
    std::uint32_t remaining = length;
    while (remaining != 0) {
        const size_t request = static_cast<size_t>(
            remaining > (1U << 30U) ? (1U << 30U) : remaining);
        const ssize_t got = ::pread(impl_->fd, out, request, static_cast<off_t>(position));
        if (got < 0) {
            if (errno == EINTR) {
                continue;
            }
            return false;
        }
        if (got == 0) {
            return false;
        }
        out += got;
        position += static_cast<std::uint64_t>(got);
        remaining -= static_cast<std::uint32_t>(got);
    }
    return true;
}

} // namespace ubifs
