#pragma once

#include "seccomp_unotify/status.hpp"
#include "seccomp_unotify/types.hpp"

#include <array>
#include <cstdint>

namespace seccomp_unotify {

// Transport-neutral image of struct seccomp_notif.
struct RawNotif {
    uint64_t kernel_id = 0;
    uint32_t pid = 0;
    uint32_t flags = 0;
    int nr = 0;
    uint32_t arch = 0;
    uint64_t instruction_pointer = 0;
    std::array<uint64_t, 6> args{};
};

// Transport-neutral image of struct seccomp_notif_resp.
struct RawReply {
    uint64_t kernel_id = 0;
    int64_t value = 0;
    int32_t error = 0;
    uint32_t flags = 0;
};

// Transport-neutral image of struct seccomp_notif_addfd.
struct RawAddfd {
    uint64_t kernel_id = 0;
    uint32_t flags = 0;
    uint32_t srcfd = 0;
    uint32_t newfd = 0;
    uint32_t newfd_flags = 0;
};

// Boundary between the pure C++17 state machine and the actual unotify
// protocol. The production implementation is Linux ioctl based; tests supply
// an in-memory fake to exercise every state rule deterministically.
class IUnotifyTransport {
public:
    virtual ~IUnotifyTransport() = default;

    // SECCOMP_IOCTL_NOTIF_RECV (blocking until a notification is queued).
    virtual Status recv(RawNotif& out) = 0;

    // SECCOMP_IOCTL_NOTIF_ID_VALID.
    virtual Status idValid(uint64_t kernel_id) = 0;

    // SECCOMP_IOCTL_NOTIF_SEND.
    virtual Status sendReply(const RawReply& reply) = 0;

    // SECCOMP_IOCTL_NOTIF_ADDFD. On success remote_fd receives the remote
    // process's new fd number (the ioctl return value).
    virtual Status addfd(const RawAddfd& request, int& remote_fd) = 0;

    // Underlying listener descriptor for poll() integration.
    virtual int listenerFd() const = 0;

    // Release the listener handle.
    virtual void closeListener() = 0;
};

} // namespace seccomp_unotify
