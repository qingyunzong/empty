#include "seccomp_unotify/filter.hpp"

#include <linux/filter.h>
#include <linux/seccomp.h>

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <unistd.h>

namespace seccomp_unotify {

namespace {

std::vector<sock_filter> buildUserNotifProgram(
    const std::vector<int>& trapped_syscalls) {
    std::vector<sock_filter> program;
    program.reserve(trapped_syscalls.size() + 3U);

    // A: load seccomp_data.nr.
    program.push_back(
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS,
                 static_cast<uint32_t>(offsetof(struct seccomp_data, nr))));

    // One JEQ per trapped syscall. Layout:
    //   index 0            : LD nr
    //   index 1..N         : JEQ nr_i (match -> USER_NOTIF at N+2)
    //   index N+1          : RET ALLOW
    //   index N+2          : RET USER_NOTIF
    // The jump at index 1+i must skip (N - i) following instructions to
    // land on the USER_NOTIF return (jt is relative to the next instruction).
    const std::size_t count = trapped_syscalls.size();
    for (std::size_t i = 0; i < count; ++i) {
        const uint8_t jump_offset = static_cast<uint8_t>(count - i);
        program.push_back(BPF_JUMP(
            BPF_JMP | BPF_JEQ | BPF_K,
            static_cast<uint32_t>(trapped_syscalls[i]),
            jump_offset,
            0));
    }

    program.push_back(BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW));
    program.push_back(
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_USER_NOTIF));
    return program;
}

} // namespace

Status installUserNotifListener(const std::vector<int>& trapped_syscalls,
                                int& listener_fd,
                                const UserNotifFilterOptions& options) {
    listener_fd = -1;
    if (trapped_syscalls.empty()) {
        return Status::invalidArgument();
    }

    std::vector<sock_filter> program = buildUserNotifProgram(trapped_syscalls);
    struct sock_fprog filter_program;
    filter_program.len = static_cast<unsigned short>(program.size());
    filter_program.filter = program.data();

    if (options.set_no_new_privs) {
        if (::prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0) {
            return Status::fromErrno(errno);
        }
    }

    const unsigned long flags =
        static_cast<unsigned long>(SECCOMP_FILTER_FLAG_NEW_LISTENER) |
        static_cast<unsigned long>(options.extra_flags);

    const long result =
        ::syscall(SYS_seccomp, SECCOMP_SET_MODE_FILTER, flags,
                  &filter_program);
    if (result < 0) {
        return Status::fromErrno(errno);
    }

    listener_fd = static_cast<int>(result);
    return Status::success();
}

Status installUserNotifListener(std::initializer_list<int> trapped_syscalls,
                                int& listener_fd,
                                const UserNotifFilterOptions& options) {
    return installUserNotifListener(
        std::vector<int>{trapped_syscalls.begin(), trapped_syscalls.end()},
        listener_fd, options);
}

bool userNotifSupported() noexcept {
    uint32_t action = SECCOMP_RET_USER_NOTIF;
    const long result =
        ::syscall(SYS_seccomp, SECCOMP_GET_ACTION_AVAIL, 0, &action);
    return result == 0;
}

} // namespace seccomp_unotify
