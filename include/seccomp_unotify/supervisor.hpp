#pragma once

#include "seccomp_unotify/coordinator.hpp"
#include "seccomp_unotify/transport.hpp"
#include "seccomp_unotify/types.hpp"

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

namespace seccomp_unotify {

struct SupervisorConfig {
    // Number of worker threads invoking the user handler.
    unsigned int worker_threads = 4;

    // poll() granularity for the receiver loop so stop() is prompt.
    int recv_poll_timeout_ms = 100;

    // Errno used to wake notifications still pending at shutdown.
    int shutdown_errno = kDisconnectWakeErrno;
};

// Mutable per-notification context handed to the handler. It binds the
// snapshot notification to the coordinator so handlers can run the mandated
// TOCTOU re-validation and the SEND/ADDFD operations.
class HandlerContext {
public:
    HandlerContext(Coordinator& coordinator, Notification notification)
        : coordinator_(coordinator), notification_(std::move(notification)) {}

    const Notification& notification() const noexcept { return notification_; }
    uint64_t id() const noexcept { return notification_.id; }
    uint64_t kernelId() const noexcept { return notification_.kernel_id; }
    uint32_t pid() const noexcept { return notification_.pid; }
    const SyscallInfo& syscall() const noexcept {
        return notification_.syscall;
    }

    // Re-run SECCOMP_IOCTL_NOTIF_ID_VALID (call around sensitive memory
    // reads / FD injection to close the TOCTOU window).
    Status validateAlive() { return coordinator_.validate(notification_.id); }

    // Custom return value / errno reply.
    Status reply(int64_t value, int error) {
        return coordinator_.reply(notification_.id,
                                  ReplyDecision{value, error, false});
    }

    // Reply with an errno (the tracee sees -error).
    Status replyError(int error) {
        return coordinator_.reply(notification_.id,
                                  ReplyDecision{0, error, false});
    }

    // SECCOMP_USER_NOTIF_FLAG_CONTINUE: let the kernel execute the original
    // syscall after the supervisor's safety review.
    Status continueSyscall() {
        return coordinator_.reply(notification_.id,
                                  ReplyDecision{0, 0, true});
    }

    // Atomic SECCOMP_IOCTL_NOTIF_ADDFD with SETFD (+ optional SEND). When
    // atomic_send is true the single ioctl injects and wakes the tracee with
    // the new fd; remote_fd receives the resulting target fd.
    Status injectFd(int srcfd, int target_fd, int newfd_flags,
                     bool atomic_send, int& remote_fd) {
        return coordinator_.injectFd(notification_.id, srcfd, target_fd,
                                     newfd_flags, atomic_send, remote_fd);
    }

    // Convenience for the common container-runtime path:
    // ADDFD(SETFD|SEND) atomically injects srcfd at target_fd and completes
    // the intercepted syscall so the tracee returns target_fd.
    Status injectFdAtomic(int srcfd, int target_fd, int newfd_flags,
                         int& remote_fd) {
        return injectFd(srcfd, target_fd, newfd_flags, true, remote_fd);
    }

    Coordinator& coordinator() noexcept { return coordinator_; }

private:
    Coordinator& coordinator_;
    Notification notification_;
};

using NotificationHandler = std::function<void(HandlerContext&)>;

// Multi-tracee concurrent interception scheduler.
//
// One receiver thread drains SECCOMP_IOCTL_NOTIF_RECV into a thread-safe
// queue; a pool of worker threads dispatches notifications to the embedder
// handler. The Coordinator registry is fully thread-safe and serializes
// per-notification protocol operations.
//
// stop()/destructor: stop intake, drain queued work, join all threads, then
// force-reply every still-SENT notification with ENOSYS and close the listener,
// so no tracee can remain stuck.
class Supervisor {
public:
    Supervisor(std::unique_ptr<IUnotifyTransport> transport,
                SupervisorConfig config = {});
    ~Supervisor();

    Supervisor(const Supervisor&) = delete;
    Supervisor& operator=(const Supervisor&) = delete;

    void setHandler(NotificationHandler handler);
    Status start();
    void stop();

    bool running() const noexcept;
    size_t handledCount() const noexcept;
    size_t queuedCount() const;

    // Wait until at least `target` notifications have been handled or the
    // timeout elapses. Returns false on timeout.
    bool waitForHandled(size_t target, int timeout_ms);

    Coordinator& coordinator() noexcept { return coordinator_; }
    const Coordinator& coordinator() const noexcept { return coordinator_; }

private:
    void receiverLoop();
    void workerLoop();

    SupervisorConfig config_;
    Coordinator coordinator_;
    NotificationHandler handler_;

    std::thread receiver_;
    std::vector<std::thread> workers_;

    mutable std::mutex queue_mutex_;
    std::condition_variable queue_cv_;
    std::deque<Notification> queue_;

    std::atomic<bool> running_{false};
    std::atomic<size_t> handled_{0};

    mutable std::mutex count_mutex_;
    std::condition_variable count_cv_;
};

} // namespace seccomp_unotify
