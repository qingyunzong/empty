#include "test_util.hpp"

#include <cerrno>
#include <cstdarg>
#include <sys/prctl.h>

namespace su_test {

bool writeAll(int fd, const void* data, std::size_t length) {
    const auto* cursor = static_cast<const unsigned char*>(data);
    std::size_t remaining = length;
    while (remaining > 0) {
        const ssize_t written = ::write(fd, cursor, remaining);
        if (written < 0) {
            if (errno == EINTR) {
                continue;
            }
            return false;
        }
        cursor += static_cast<std::size_t>(written);
        remaining -= static_cast<std::size_t>(written);
    }
    return true;
}

bool LineReader::next(std::string& line, int timeout_ms) {
    for (;;) {
        const std::size_t newline = buffer_.find('\n');
        if (newline != std::string::npos) {
            line = buffer_.substr(0, newline);
            buffer_.erase(0, newline + 1);
            return true;
        }

        struct pollfd descriptor;
        descriptor.fd = fd_;
        descriptor.events = POLLIN;
        descriptor.revents = 0;
        const int poll_result = ::poll(&descriptor, 1, timeout_ms);
        if (poll_result <= 0) {
            if (poll_result == 0) {
                return false;
            }
            if (errno == EINTR) {
                continue;
            }
            return false;
        }
        if ((descriptor.revents & POLLIN) == 0) {
            if ((descriptor.revents & (POLLHUP | POLLERR)) != 0 &&
                !buffer_.empty()) {
                line = buffer_;
                buffer_.clear();
                return true;
            }
            return false;
        }

        char chunk[256];
        const ssize_t read_count = ::read(fd_, chunk, sizeof(chunk));
        if (read_count < 0) {
            if (errno == EINTR) {
                continue;
            }
            return false;
        }
        if (read_count == 0) {
            if (!buffer_.empty()) {
                line = buffer_;
                buffer_.clear();
                return true;
            }
            return false;
        }
        buffer_.append(chunk, static_cast<std::size_t>(read_count));
    }
}

void setNoNewPrivs() {
    ::prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0);
}

void setSubreaper() {
    ::prctl(PR_SET_CHILD_SUBREAPER, 1, 0, 0, 0);
}

bool reapChild(pid_t pid, int timeout_ms, int& wait_status) {
    const int step_ms = 20;
    int waited = 0;
    for (;;) {
        const pid_t result = ::waitpid(pid, &wait_status, WNOHANG);
        if (result == pid) {
            return true;
        }
        if (result < 0) {
            return false;
        }
        if (waited >= timeout_ms) {
            ::kill(pid, SIGKILL);
            ::waitpid(pid, &wait_status, 0);
            return false;
        }
        ::usleep(static_cast<useconds_t>(step_ms * 1000));
        waited += step_ms;
    }
}

void writeLine(int fd, const char* format, ...) {
    char buffer[256];
    va_list args;
    va_start(args, format);
    const int length = std::vsnprintf(buffer, sizeof(buffer), format, args);
    va_end(args);
    if (length > 0) {
        const auto total = static_cast<std::size_t>(length);
        writeAll(fd, buffer, total < sizeof(buffer) ? total : sizeof(buffer) - 1);
    }
}

} // namespace su_test
