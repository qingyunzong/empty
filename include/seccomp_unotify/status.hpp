#pragma once

#include <cerrno>
#include <string>

namespace seccomp_unotify {

// Errno-style status. A zero code means success; otherwise the code is a
// POSIX/Linux errno value (ENOENT, EINVAL, ENOSYS, ...). The library never
// throws to report protocol failures: callers branch on Status::code().
class Status {
public:
    constexpr Status() noexcept : code_(0) {}
    explicit constexpr Status(int errno_code) noexcept : code_(errno_code) {}

    static constexpr Status success() noexcept { return Status(0); }
    static Status fromErrno(int errno_code = errno) noexcept {
        return Status(errno_code);
    }
    static constexpr Status invalidArgument() noexcept {
        return Status(EINVAL);
    }
    static constexpr Status noEntry() noexcept { return Status(ENOENT); }
    static constexpr Status notSupported() noexcept { return Status(ENOSYS); }
    static constexpr Status timedOut() noexcept { return Status(ETIMEDOUT); }

    constexpr bool ok() const noexcept { return code_ == 0; }
    explicit constexpr operator bool() const noexcept { return ok(); }
    constexpr int code() const noexcept { return code_; }

    // Human readable description (thread-safe enough for logging).
    std::string message() const;
    const char* codeName() const noexcept;

    friend constexpr bool operator==(Status lhs, Status rhs) noexcept {
        return lhs.code_ == rhs.code_;
    }
    friend constexpr bool operator!=(Status lhs, Status rhs) noexcept {
        return lhs.code_ != rhs.code_;
    }

private:
    int code_ = 0;
};

} // namespace seccomp_unotify
