#pragma once

#include "seccomp_unotify/status.hpp"
#include "seccomp_unotify/transport.hpp"
#include "seccomp_unotify/types.hpp"

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace seccomp_unotify {

// Global, strictly monotonic 64-bit id allocator. Every successful RECV in a
// Coordinator gets the next value; fetch_add gives each thread a distinct,
// ordered token and overflow is not reachable in practice.
class MonotonicIdAllocator {
public:
    explicit MonotonicIdAllocator(uint64_t start = 1) noexcept : next_(start) {}

    uint64_t next() noexcept {
        return next_.fetch_add(1, std::memory_order_relaxed);
    }
    uint64_t latest() const noexcept {
        return next_.load(std::memory_order_relaxed) - 1U;
    }

private:
    std::atomic<uint64_t> next_;
};

// Mutable record owned by the registry. The per-record mutex serializes all
// protocol operations (VALID/SEND/ADDFD) on the same notification so that the
// TOCTOU check -> kernel operation -> state transition sequence is atomic with
// respect to concurrent supervisor threads and shutdown cleanup.
struct NotificationRecord {
    Notification notification;
    std::mutex operation_mutex;
};

// Thread-safe interception coordinator: owns the notification registry and
// enforces the INIT -> SENT -> REPLIED / DEAD lifecycle plus the protocol
// validation rules. All kernel access goes through IUnotifyTransport, which
// makes the exact same state machine run against the real ioctl backend or an
// in-memory fake.
class Coordinator {
public:
    explicit Coordinator(std::unique_ptr<IUnotifyTransport> transport,
                         uint64_t id_start = 1);
    ~Coordinator();

    Coordinator(const Coordinator&) = delete;
    Coordinator& operator=(const Coordinator&) = delete;

    // RECV operation: fetch one kernel notification, allocate a library
    // monotonic id and register it in SENT state. Blocking.
    Status recv(Notification& out);

    // ID_VALID operation with a local lifecycle gate. Performs the kernel
    // token check; on ENOENT the record is moved to DEAD.
    Status validate(uint64_t id);

    // SEND operation. Rejects duplicate replies and operations on non-SENT
    // records with ENOENT; rejects CONTINUE+nonzero-error and out-of-range
    // errno/flags with EINVAL before touching the transport.
    Status reply(uint64_t id, const ReplyDecision& decision);

    // ADDFD operation. `request.atomic_send` selects SECCOMP_ADDFD_FLAG_SEND;
    // on success with the SEND flag the record moves to REPLIED, otherwise it
    // stays SENT so the caller can SEND separately. On ENOENT (tracee gone)
    // the record is moved to DEAD and no injection is committed.
    Status addfd(uint64_t id, const AddfdRequest& request, int& remote_fd);

    // Convenience wrapper around addfd(). `target_fd >= 0` implies SETFD.
    Status injectFd(uint64_t id, int srcfd, int target_fd, int newfd_flags,
                    bool atomic_send, int& remote_fd);

    // Disconnect cleanup: for every still-SENT notification issue a SEND with
    // `wake_errno` (default ENOSYS) so blocked tracees wake with -ENOSYS,
    // then close the listener. Idempotent. ENOENT for a concurrently dead
    // token is tolerated.
    Status shutdown(int wake_errno = kDisconnectWakeErrno);

    // Close the listen handle without sending per-notification replies.
    // When the last listener reference is released the kernel terminates every
    // suspended notification and wakes its Tracee with -ENOSYS (the same
    // backstop used when a Supervisor process dies abnormally). Records still
    // SENT are moved to DEAD because their tokens are invalidated. Marks the
    // coordinator shutdown as done so the destructor does not reply again.
    Status closeListenerRelease();

    // Snapshot / observability.
    NotifyState stateOf(uint64_t id) const;
    bool snapshot(uint64_t id, Notification& out) const;
    size_t pendingCount() const;
    size_t recordCount() const;
    std::vector<uint64_t> pendingIds() const;
    uint64_t lastAllocatedId() const;
    IUnotifyTransport& transport() const;

    // Erase terminal (REPLIED/DEAD) records; returns how many were removed.
    size_t gcTerminal();

private:
    using RecordPtr = std::shared_ptr<NotificationRecord>;

    RecordPtr lookup(uint64_t id) const;
    Status validateTokenLocked(const RecordPtr& record);
    Status sendReplyLocked(const RecordPtr& record, const ReplyDecision& decision);
    Status addfdLocked(const RecordPtr& record, const AddfdRequest& request,
                       int& remote_fd);
    void markDeadLocked(const RecordPtr& record);
    static std::chrono::steady_clock::time_point now();

    std::unique_ptr<IUnotifyTransport> transport_;
    MonotonicIdAllocator ids_;

    mutable std::mutex registry_mutex_;
    std::unordered_map<uint64_t, RecordPtr> records_;

    std::mutex shutdown_mutex_;
    bool shutdown_done_ = false;
};

// Pure protocol decision validation used by Coordinator and exposed for
// unit tests. Returns EINVAL for every rule violation.
Status validateReplyDecision(const ReplyDecision& decision) noexcept;
Status validateAddfdRequest(const AddfdRequest& request) noexcept;

} // namespace seccomp_unotify
