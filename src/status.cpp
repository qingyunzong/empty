#include "seccomp_unotify/status.hpp"

#include <cstring>

namespace seccomp_unotify {

std::string Status::message() const {
    if (code_ == 0) {
        return std::string{"ok"};
    }
    char buffer[256] = {};
#if defined(__GLIBC__)
    const char* text = ::strerror_r(code_, buffer, sizeof(buffer));
    if (text == nullptr) {
        text = buffer;
    }
    return std::string{text};
#else
    if (::strerror_r(code_, buffer, sizeof(buffer)) == 0) {
        return std::string{buffer};
    }
    return std::string{"errno "} + std::to_string(code_);
#endif
}

const char* Status::codeName() const noexcept {
    switch (code_) {
        case 0:
            return "OK";
        case ENOENT:
            return "ENOENT";
        case EINVAL:
            return "EINVAL";
        case EAGAIN:
            return "EAGAIN";
        case EBUSY:
            return "EBUSY";
        case EFAULT:
            return "EFAULT";
        case ENOSYS:
            return "ENOSYS";
        case EINTR:
            return "EINTR";
        case EPERM:
            return "EPERM";
        case ETIMEDOUT:
            return "ETIMEDOUT";
        case ESRCH:
            return "ESRCH";
        default:
            return "UNKNOWN_ERRNO";
    }
}

} // namespace seccomp_unotify
