#pragma once

#include "seccomp_unotify/status.hpp"

#include <cstdint>
#include <initializer_list>
#include <vector>

namespace seccomp_unotify {

struct UserNotifFilterOptions {
    // Set PR_SET_NO_NEW_PRIVS before installing the filter (required for
    // unprivileged seccomp use on some kernels/configurations).
    bool set_no_new_privs = true;

    // Raw extra SECCOMP_FILTER_FLAG_* bits (e.g. WAIT_KILLABLE_RECV).
    uint32_t extra_flags = 0;
};

// Build a cBPF program that returns SECCOMP_RET_USER_NOTIF for every syscall
// number in `trapped` and SECCOMP_RET_ALLOW for all others, then install it
// with SECCOMP_FILTER_FLAG_NEW_LISTENER. On success `listener_fd` owns the
// unotify listener descriptor (use it with RealUnotifyTransport).
//
// Note: the kernel allows one active NEW_LISTENER per process; close the
// previous listener before installing another. Filters themselves accumulate
// and are inherited across fork/exec.
Status installUserNotifListener(const std::vector<int>& trapped_syscalls,
                                int& listener_fd,
                                const UserNotifFilterOptions& options = {});

// initializer_list convenience overload.
Status installUserNotifListener(std::initializer_list<int> trapped_syscalls,
                                int& listener_fd,
                                const UserNotifFilterOptions& options = {});

// True when the running kernel exposes SECCOMP_RET_USER_NOTIF via the
// SECCOMP_GET_ACTION_AVAIL query (Linux 5.0+ with unotify).
bool userNotifSupported() noexcept;

} // namespace seccomp_unotify
