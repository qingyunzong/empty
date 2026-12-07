#pragma once

#include "seccomp_unotify/transport.hpp"

#include <array>
#include <cstdint>
#include <deque>
#include <mutex>
#include <unordered_set>
#include <vector>

namespace su_test {

// In-memory unotify kernel emulator used by the pure state-machine tests.
// It records every protocol operation and can script token death (the
// SIGKILL / PID-reuse / listener-release condition) for TOCTOU tests.
class FakeTransport final : public seccomp_unotify::IUnotifyTransport {
public:
    struct Incoming {
        uint64_t kernel_id = 1;
        uint32_t pid = 100;
        uint32_t flags = 0;
        int nr = 0;
        uint32_t arch = 0xc000003eU;
        uint64_t instruction_pointer = 0x401000ULL;
        std::array<uint64_t, 6> args{};
    };

    struct AddfdRecord {
        seccomp_unotify::RawAddfd request;
        int result_fd;
    };

    void enqueue(const Incoming& incoming) {
        std::lock_guard<std::mutex> lock(mutex_);
        inbox_.push_back(incoming);
    }

    // Simulate the tracee being killed / its token becoming invalid.
    void killToken(uint64_t kernel_id) {
        std::lock_guard<std::mutex> lock(mutex_);
        dead_tokens_.insert(kernel_id);
    }

    void setAddfdResultFd(int fd) noexcept { addfd_result_fd_ = fd; }

    std::vector<seccomp_unotify::RawReply> replies() {
        std::lock_guard<std::mutex> lock(mutex_);
        return replies_;
    }

    std::vector<AddfdRecord> addfdCalls() {
        std::lock_guard<std::mutex> lock(mutex_);
        return addfd_calls_;
    }

    std::vector<uint64_t> validations() {
        std::lock_guard<std::mutex> lock(mutex_);
        return validations_;
    }

    bool listenerClosed() {
        std::lock_guard<std::mutex> lock(mutex_);
        return listener_closed_;
    }

    std::size_t inboxSize() {
        std::lock_guard<std::mutex> lock(mutex_);
        return inbox_.size();
    }

    seccomp_unotify::Status recv(seccomp_unotify::RawNotif& out) override {
        std::lock_guard<std::mutex> lock(mutex_);
        if (inbox_.empty()) {
            return seccomp_unotify::Status::fromErrno(EAGAIN);
        }
        Incoming incoming = inbox_.front();
        inbox_.pop_front();

        out.kernel_id = incoming.kernel_id;
        out.pid = incoming.pid;
        out.flags = incoming.flags;
        out.nr = incoming.nr;
        out.arch = incoming.arch;
        out.instruction_pointer = incoming.instruction_pointer;
        out.args = incoming.args;
        return seccomp_unotify::Status::success();
    }

    seccomp_unotify::Status idValid(uint64_t kernel_id) override {
        std::lock_guard<std::mutex> lock(mutex_);
        validations_.push_back(kernel_id);
        if (dead_tokens_.count(kernel_id) != 0) {
            return seccomp_unotify::Status::noEntry();
        }
        return seccomp_unotify::Status::success();
    }

    seccomp_unotify::Status sendReply(
        const seccomp_unotify::RawReply& reply) override {
        std::lock_guard<std::mutex> lock(mutex_);
        if (dead_tokens_.count(reply.kernel_id) != 0) {
            return seccomp_unotify::Status::noEntry();
        }
        replies_.push_back(reply);
        consumed_tokens_.insert(reply.kernel_id);
        return seccomp_unotify::Status::success();
    }

    seccomp_unotify::Status addfd(const seccomp_unotify::RawAddfd& request,
                                 int& remote_fd) override {
        std::lock_guard<std::mutex> lock(mutex_);
        addfd_calls_.push_back(AddfdRecord{request, addfd_result_fd_});
        if (dead_tokens_.count(request.kernel_id) != 0) {
            remote_fd = -1;
            return seccomp_unotify::Status::noEntry();
        }
        remote_fd = addfd_result_fd_;
        if ((request.flags & seccomp_unotify::kAddfdFlagSend) != 0U) {
            consumed_tokens_.insert(request.kernel_id);
        }
        return seccomp_unotify::Status::success();
    }

    int listenerFd() const override { return 999; }

    void closeListener() override {
        std::lock_guard<std::mutex> lock(mutex_);
        listener_closed_ = true;
    }

private:
    mutable std::mutex mutex_;
    std::deque<Incoming> inbox_;
    std::unordered_set<uint64_t> dead_tokens_;
    std::unordered_set<uint64_t> consumed_tokens_;
    std::vector<seccomp_unotify::RawReply> replies_;
    std::vector<AddfdRecord> addfd_calls_;
    std::vector<uint64_t> validations_;
    bool listener_closed_ = false;
    int addfd_result_fd_ = 100;
};

} // namespace su_test
