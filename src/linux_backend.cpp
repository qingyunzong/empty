#include "seccomp_unotify/linux_backend.hpp"

#include <linux/seccomp.h>

#include <cerrno>
#include <cstring>
#include <sys/ioctl.h>
#include <unistd.h>

namespace seccomp_unotify {

RealUnotifyTransport::RealUnotifyTransport(int listener_fd) noexcept
    : fd_(listener_fd) {}

RealUnotifyTransport::~RealUnotifyTransport() {
    closeListener();
}

int RealUnotifyTransport::listenerFd() const {
    return fd_;
}

void RealUnotifyTransport::closeListener() {
    if (fd_ >= 0) {
        ::close(fd_);
        fd_ = -1;
    }
}

Status RealUnotifyTransport::recv(RawNotif& out) {
    if (fd_ < 0) {
        return Status::fromErrno(EBADF);
    }

    struct seccomp_notif notification;
    std::memset(&notification, 0, sizeof(notification));

    const long result = ::ioctl(fd_, SECCOMP_IOCTL_NOTIF_RECV, &notification);
    if (result < 0) {
        return Status::fromErrno(errno);
    }

    out.kernel_id = notification.id;
    out.pid = notification.pid;
    out.flags = notification.flags;
    out.nr = notification.data.nr;
    out.arch = notification.data.arch;
    out.instruction_pointer = notification.data.instruction_pointer;
    for (size_t i = 0; i < out.args.size(); ++i) {
        out.args[i] = notification.data.args[i];
    }
    return Status::success();
}

Status RealUnotifyTransport::idValid(uint64_t kernel_id) {
    if (fd_ < 0) {
        return Status::fromErrno(EBADF);
    }

    uint64_t token = kernel_id;
    const long result =
        ::ioctl(fd_, SECCOMP_IOCTL_NOTIF_ID_VALID, &token);
    if (result < 0) {
        return Status::fromErrno(errno);
    }
    return Status::success();
}

Status RealUnotifyTransport::sendReply(const RawReply& reply) {
    if (fd_ < 0) {
        return Status::fromErrno(EBADF);
    }

    struct seccomp_notif_resp response;
    std::memset(&response, 0, sizeof(response));
    response.id = reply.kernel_id;
    response.val = reply.value;
    response.error = reply.error;
    response.flags = reply.flags;

    const long result = ::ioctl(fd_, SECCOMP_IOCTL_NOTIF_SEND, &response);
    if (result < 0) {
        return Status::fromErrno(errno);
    }
    return Status::success();
}

Status RealUnotifyTransport::addfd(const RawAddfd& request, int& remote_fd) {
    remote_fd = -1;
    if (fd_ < 0) {
        return Status::fromErrno(EBADF);
    }

    struct seccomp_notif_addfd addfd_request;
    std::memset(&addfd_request, 0, sizeof(addfd_request));
    addfd_request.id = request.kernel_id;
    addfd_request.flags = request.flags;
    addfd_request.srcfd = request.srcfd;
    addfd_request.newfd = request.newfd;
    addfd_request.newfd_flags = request.newfd_flags;

    const long result =
        ::ioctl(fd_, SECCOMP_IOCTL_NOTIF_ADDFD, &addfd_request);
    if (result < 0) {
        return Status::fromErrno(errno);
    }
    // The ioctl return value is the remote process's new fd number.
    remote_fd = static_cast<int>(result);
    return Status::success();
}

} // namespace seccomp_unotify
