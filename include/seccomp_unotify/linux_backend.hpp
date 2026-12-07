#pragma once

#include "seccomp_unotify/transport.hpp"

namespace seccomp_unotify {

// Production IUnotifyTransport backed by a Linux seccomp-unotify listener fd
// (SECCOMP_IOCTL_NOTIF_RECV / ID_VALID / SEND / ADDFD). The fd is owned and
// closed by this object; the descriptor is typically produced by
// installUserNotifListener().
class RealUnotifyTransport final : public IUnotifyTransport {
public:
    explicit RealUnotifyTransport(int listener_fd) noexcept;
    ~RealUnotifyTransport() override;

    RealUnotifyTransport(const RealUnotifyTransport&) = delete;
    RealUnotifyTransport& operator=(const RealUnotifyTransport&) = delete;

    Status recv(RawNotif& out) override;
    Status idValid(uint64_t kernel_id) override;
    Status sendReply(const RawReply& reply) override;
    Status addfd(const RawAddfd& request, int& remote_fd) override;
    int listenerFd() const override;
    void closeListener() override;

private:
    int fd_;
};

} // namespace seccomp_unotify
