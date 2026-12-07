#include "seccomp_unotify/coordinator.hpp"

#include <chrono>
#include <utility>

namespace seccomp_unotify {

namespace {

using Clock = std::chrono::steady_clock;

} // namespace

Coordinator::Coordinator(std::unique_ptr<IUnotifyTransport> transport,
                         uint64_t id_start)
    : transport_(std::move(transport)), ids_(id_start) {}

Coordinator::~Coordinator() {
    // Guarantee the disconnect wake-up even if an embedder never calls
    // shutdown(); the call is idempotent and also releases the listener.
    (void)shutdown(kDisconnectWakeErrno);
}

std::chrono::steady_clock::time_point Coordinator::now() {
    return Clock::now();
}

Status validateReplyDecision(const ReplyDecision& decision) noexcept {
    if (decision.error < 0 || decision.error > kMaxErrno) {
        return Status::invalidArgument();
    }
    // SECCOMP_USER_NOTIF_FLAG_CONTINUE asks the kernel to run the original
    // syscall; reporting a nonzero errno together with it is contradictory
    // and rejected with EINVAL (the kernel would reject it as well).
    if (decision.continue_syscall && decision.error != 0) {
        return Status::invalidArgument();
    }
    return Status::success();
}

Status validateAddfdRequest(const AddfdRequest& request) noexcept {
    if (request.srcfd < 0) {
        return Status::invalidArgument();
    }
    if (request.target_fd < -1) {
        return Status::invalidArgument();
    }
    if (request.newfd_flags < 0) {
        return Status::invalidArgument();
    }
    return Status::success();
}

Coordinator::RecordPtr Coordinator::lookup(uint64_t id) const {
    std::lock_guard<std::mutex> registry_lock(registry_mutex_);
    auto it = records_.find(id);
    if (it == records_.end()) {
        return nullptr;
    }
    return it->second;
}

void Coordinator::markDeadLocked(const RecordPtr& record) {
    Notification& notification = record->notification;
    if (advanceState(notification.state, NotifyState::Dead)) {
        notification.finished_at = now();
    }
}

// Caller holds record->operation_mutex and the record is in SENT state.
Status Coordinator::validateTokenLocked(const RecordPtr& record) {
    Status status = transport_->idValid(record->notification.kernel_id);
    if (!status.ok() && status.code() == ENOENT) {
        // Tracee was SIGKILLed, its PID was reused or the listener was
        // released: the token can never be used again.
        markDeadLocked(record);
    }
    return status;
}

// Caller holds record->operation_mutex and the record is in SENT state.
Status Coordinator::sendReplyLocked(const RecordPtr& record,
                                     const ReplyDecision& decision) {
    // TOCTOU gate immediately before the sensitive SEND operation.
    Status valid = validateTokenLocked(record);
    if (!valid.ok()) {
        return valid;
    }

    RawReply raw_reply{};
    raw_reply.kernel_id = record->notification.kernel_id;
    raw_reply.value = decision.value;
    raw_reply.error = static_cast<int32_t>(decision.error);
    raw_reply.flags =
        decision.continue_syscall ? kUserNotifFlagContinue : uint32_t{0};

    Status sent = transport_->sendReply(raw_reply);
    if (!sent.ok()) {
        if (sent.code() == ENOENT) {
            markDeadLocked(record);
        }
        return sent;
    }

    Notification& notification = record->notification;
    if (advanceState(notification.state, NotifyState::Replied)) {
        notification.finished_at = now();
    }
    return Status::success();
}

// Caller holds record->operation_mutex and the record is in SENT state.
Status Coordinator::addfdLocked(const RecordPtr& record,
                                const AddfdRequest& request,
                                int& remote_fd) {
    // TOCTOU gate before the sensitive FD injection.
    Status valid = validateTokenLocked(record);
    if (!valid.ok()) {
        return valid;
    }

    RawAddfd raw_request{};
    raw_request.kernel_id = record->notification.kernel_id;
    uint32_t flags = 0;
    if (request.target_fd >= 0) {
        flags |= kAddfdFlagSetFd;
    }
    if (request.atomic_send) {
        flags |= kAddfdFlagSend;
    }
    raw_request.flags = flags;
    raw_request.srcfd = static_cast<uint32_t>(request.srcfd);
    raw_request.newfd = request.target_fd >= 0
                            ? static_cast<uint32_t>(request.target_fd)
                            : uint32_t{0};
    raw_request.newfd_flags = static_cast<uint32_t>(request.newfd_flags);

    Status added = transport_->addfd(raw_request, remote_fd);
    if (!added.ok()) {
        // ENOENT means the tracee vanished while the injection was in flight;
        // the kernel commits no fd and the record is cleaned up as DEAD.
        if (added.code() == ENOENT) {
            markDeadLocked(record);
        }
        return added;
    }

    if (request.atomic_send) {
        // SETFD|SEND completed atomically: the kernel already woke the tracee
        // with the injected fd as the syscall result.
        Notification& notification = record->notification;
        if (advanceState(notification.state, NotifyState::Replied)) {
            notification.finished_at = now();
        }
    }
    return Status::success();
}

Status Coordinator::recv(Notification& out) {
    if (!transport_) {
        return Status::fromErrno(EBADF);
    }

    RawNotif raw{};
    Status received = transport_->recv(raw);
    if (!received.ok()) {
        return received;
    }

    auto record = std::make_shared<NotificationRecord>();
    Notification& notification = record->notification;
    notification.id = ids_.next();
    notification.kernel_id = raw.kernel_id;
    notification.pid = raw.pid;
    notification.flags = raw.flags;
    notification.syscall.nr = raw.nr;
    notification.syscall.arch = raw.arch;
    notification.syscall.instruction_pointer = raw.instruction_pointer;
    notification.syscall.args = raw.args;
    const auto timestamp = now();
    notification.created_at = timestamp;
    notification.sent_at = timestamp;
    notification.state = NotifyState::Init;

    // Explicit INIT -> SENT edge for the freshly allocated record.
    if (!advanceState(notification.state, NotifyState::Sent)) {
        return Status::fromErrno(EINVAL);
    }

    {
        std::lock_guard<std::mutex> registry_lock(registry_mutex_);
        records_.emplace(notification.id, record);
    }

    out = notification;
    return Status::success();
}

Status Coordinator::validate(uint64_t id) {
    RecordPtr record = lookup(id);
    if (!record) {
        return Status::noEntry();
    }
    std::lock_guard<std::mutex> operation_lock(record->operation_mutex);
    if (record->notification.state != NotifyState::Sent) {
        return Status::noEntry();
    }
    return validateTokenLocked(record);
}

Status Coordinator::reply(uint64_t id, const ReplyDecision& decision) {
    Status decision_check = validateReplyDecision(decision);
    if (!decision_check.ok()) {
        return decision_check;
    }

    RecordPtr record = lookup(id);
    if (!record) {
        return Status::noEntry();
    }
    std::lock_guard<std::mutex> operation_lock(record->operation_mutex);
    if (record->notification.state != NotifyState::Sent) {
        // Duplicate reply, reply after ADDFD+SEND or operation on a DEAD /
        // REPLIED record all surface as ENOENT, matching the kernel token rule.
        return Status::noEntry();
    }
    return sendReplyLocked(record, decision);
}

Status Coordinator::addfd(uint64_t id, const AddfdRequest& request,
                         int& remote_fd) {
    remote_fd = -1;
    Status request_check = validateAddfdRequest(request);
    if (!request_check.ok()) {
        return request_check;
    }

    RecordPtr record = lookup(id);
    if (!record) {
        return Status::noEntry();
    }
    std::lock_guard<std::mutex> operation_lock(record->operation_mutex);
    if (record->notification.state != NotifyState::Sent) {
        return Status::noEntry();
    }
    return addfdLocked(record, request, remote_fd);
}

Status Coordinator::injectFd(uint64_t id, int srcfd, int target_fd,
                             int newfd_flags, bool atomic_send,
                             int& remote_fd) {
    AddfdRequest request{srcfd, target_fd, newfd_flags, atomic_send};
    return addfd(id, request, remote_fd);
}

Status Coordinator::shutdown(int wake_errno) {
    std::lock_guard<std::mutex> shutdown_lock(shutdown_mutex_);
    if (shutdown_done_) {
        return Status::success();
    }
    shutdown_done_ = true;

    std::vector<RecordPtr> pending;
    {
        std::lock_guard<std::mutex> registry_lock(registry_mutex_);
        pending.reserve(records_.size());
        for (const auto& entry : records_) {
            const RecordPtr& record = entry.second;
            std::lock_guard<std::mutex> operation_lock(record->operation_mutex);
            if (record->notification.state == NotifyState::Sent) {
                pending.push_back(record);
            }
        }
    }

    Status first_error = Status::success();
    const ReplyDecision wake_decision{0, wake_errno, false};
    for (const RecordPtr& record : pending) {
        std::lock_guard<std::mutex> operation_lock(record->operation_mutex);
        if (record->notification.state != NotifyState::Sent) {
            continue;
        }
        Status result = sendReplyLocked(record, wake_decision);
        if (!result.ok() && result.code() != ENOENT && first_error.ok()) {
            first_error = result;
        }
    }

    if (transport_) {
        transport_->closeListener();
    }
    return first_error;
}

Status Coordinator::closeListenerRelease() {
    std::lock_guard<std::mutex> shutdown_lock(shutdown_mutex_);
    if (shutdown_done_) {
        if (transport_) {
            transport_->closeListener();
        }
        return Status::success();
    }
    shutdown_done_ = true;

    std::vector<RecordPtr> pending;
    {
        std::lock_guard<std::mutex> registry_lock(registry_mutex_);
        pending.reserve(records_.size());
        for (const auto& entry : records_) {
            const RecordPtr& record = entry.second;
            std::lock_guard<std::mutex> operation_lock(record->operation_mutex);
            if (record->notification.state == NotifyState::Sent) {
                pending.push_back(record);
            }
        }
    }

    // The kernel releases the waiters on the final listener close and returns
    // -ENOSYS to each Tracee; locally the tokens become invalid.
    for (const RecordPtr& record : pending) {
        std::lock_guard<std::mutex> operation_lock(record->operation_mutex);
        markDeadLocked(record);
    }

    if (transport_) {
        transport_->closeListener();
    }
    return Status::success();
}

NotifyState Coordinator::stateOf(uint64_t id) const {
    RecordPtr record = lookup(id);
    if (!record) {
        return NotifyState::Dead;
    }
    std::lock_guard<std::mutex> operation_lock(record->operation_mutex);
    return record->notification.state;
}

bool Coordinator::snapshot(uint64_t id, Notification& out) const {
    RecordPtr record = lookup(id);
    if (!record) {
        return false;
    }
    std::lock_guard<std::mutex> operation_lock(record->operation_mutex);
    out = record->notification;
    return true;
}

size_t Coordinator::pendingCount() const {
    std::lock_guard<std::mutex> registry_lock(registry_mutex_);
    size_t count = 0;
    for (const auto& entry : records_) {
        std::lock_guard<std::mutex> operation_lock(entry.second->operation_mutex);
        if (entry.second->notification.state == NotifyState::Sent) {
            ++count;
        }
    }
    return count;
}

size_t Coordinator::recordCount() const {
    std::lock_guard<std::mutex> registry_lock(registry_mutex_);
    return records_.size();
}

std::vector<uint64_t> Coordinator::pendingIds() const {
    std::vector<uint64_t> ids;
    std::lock_guard<std::mutex> registry_lock(registry_mutex_);
    ids.reserve(records_.size());
    for (const auto& entry : records_) {
        std::lock_guard<std::mutex> operation_lock(entry.second->operation_mutex);
        if (entry.second->notification.state == NotifyState::Sent) {
            ids.push_back(entry.first);
        }
    }
    return ids;
}

uint64_t Coordinator::lastAllocatedId() const {
    return ids_.latest();
}

IUnotifyTransport& Coordinator::transport() const {
    return *transport_;
}

size_t Coordinator::gcTerminal() {
    std::vector<uint64_t> terminal_ids;
    {
        std::lock_guard<std::mutex> registry_lock(registry_mutex_);
        terminal_ids.reserve(records_.size());
        for (const auto& entry : records_) {
            std::lock_guard<std::mutex> operation_lock(entry.second->operation_mutex);
            const NotifyState state = entry.second->notification.state;
            if (state == NotifyState::Replied || state == NotifyState::Dead) {
                terminal_ids.push_back(entry.first);
            }
        }
    }

    size_t removed = 0;
    std::lock_guard<std::mutex> registry_lock(registry_mutex_);
    for (uint64_t id : terminal_ids) {
        removed += records_.erase(id);
    }
    return removed;
}

} // namespace seccomp_unotify
