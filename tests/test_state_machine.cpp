#include "fake_transport.hpp"
#include "test_framework.hpp"

#include "seccomp_unotify/coordinator.hpp"
#include "seccomp_unotify/types.hpp"

#include <fcntl.h>
#include <sys/syscall.h>

#include <algorithm>
#include <atomic>
#include <mutex>
#include <thread>
#include <vector>

using namespace seccomp_unotify;
using namespace su_test;

namespace {

FakeTransport::Incoming makeIncoming(uint64_t kernel_id, uint32_t pid,
                                     int syscall_nr) {
    FakeTransport::Incoming incoming;
    incoming.kernel_id = kernel_id;
    incoming.pid = pid;
    incoming.nr = syscall_nr;
    incoming.args[0] = 0x5ff000000000ULL + kernel_id;
    return incoming;
}

} // namespace

SU_TEST(lifecycle_edge_table_matches_spec) {
    SU_CHECK(canTransition(NotifyState::Init, NotifyState::Sent));
    SU_CHECK(canTransition(NotifyState::Sent, NotifyState::Replied));
    SU_CHECK(canTransition(NotifyState::Sent, NotifyState::Dead));

    SU_CHECK(!canTransition(NotifyState::Init, NotifyState::Replied));
    SU_CHECK(!canTransition(NotifyState::Init, NotifyState::Dead));
    SU_CHECK(!canTransition(NotifyState::Sent, NotifyState::Init));
    SU_CHECK(!canTransition(NotifyState::Replied, NotifyState::Sent));
    SU_CHECK(!canTransition(NotifyState::Replied, NotifyState::Dead));
    SU_CHECK(!canTransition(NotifyState::Dead, NotifyState::Sent));
    SU_CHECK(!canTransition(NotifyState::Dead, NotifyState::Replied));

    NotifyState state = NotifyState::Init;
    SU_CHECK(advanceState(state, NotifyState::Sent));
    SU_CHECK_EQ(static_cast<int>(state), static_cast<int>(NotifyState::Sent));
    SU_CHECK(!advanceState(state, NotifyState::Sent));
    SU_CHECK(advanceState(state, NotifyState::Replied));
    SU_CHECK(!advanceState(state, NotifyState::Dead));

    NotifyState dead = NotifyState::Sent;
    SU_CHECK(advanceState(dead, NotifyState::Dead));
    SU_CHECK(!advanceState(dead, NotifyState::Replied));
    SU_CHECK(std::string(toString(NotifyState::Init)) == "INIT");
    SU_CHECK(std::string(toString(NotifyState::Sent)) == "SENT");
    SU_CHECK(std::string(toString(NotifyState::Replied)) == "REPLIED");
    SU_CHECK(std::string(toString(NotifyState::Dead)) == "DEAD");
}

SU_TEST(monotonic_id_allocator_is_unique_and_ordered) {
    MonotonicIdAllocator allocator(1);
    SU_CHECK_EQ(allocator.next(), 1ULL);
    SU_CHECK_EQ(allocator.next(), 2ULL);
    SU_CHECK_EQ(allocator.latest(), 2ULL);

    constexpr int kThreads = 8;
    constexpr int kPerThread = 2000;
    MonotonicIdAllocator threaded(1);
    std::vector<uint64_t> ids;
    ids.reserve(static_cast<std::size_t>(kThreads) * kPerThread);
    std::mutex ids_mutex;
    std::vector<std::thread> threads;
    for (int thread = 0; thread < kThreads; ++thread) {
        threads.emplace_back([&] {
            for (int i = 0; i < kPerThread; ++i) {
                const uint64_t id = threaded.next();
                std::lock_guard<std::mutex> lock(ids_mutex);
                ids.push_back(id);
            }
        });
    }
    for (std::thread& thread : threads) {
        thread.join();
    }

    SU_CHECK_EQ(ids.size(), static_cast<std::size_t>(kThreads) * kPerThread);
    std::sort(ids.begin(), ids.end());
    SU_CHECK(std::adjacent_find(ids.begin(), ids.end()) == ids.end());
    SU_CHECK_EQ(ids.front(), 1ULL);
    SU_CHECK_EQ(ids.back(),
                static_cast<uint64_t>(kThreads * kPerThread));
}

SU_TEST(reply_lifecycle_duplicate_reply_and_unknown_id) {
    auto fake = std::make_unique<FakeTransport>();
    FakeTransport* raw = fake.get();
    raw->enqueue(makeIncoming(/*kernel_id=*/42, /*pid=*/7, __NR_mkdir));

    Coordinator coordinator(std::move(fake));
    Notification notification;
    SU_REQUIRE(coordinator.recv(notification).ok());

    SU_CHECK_EQ(notification.id, 1ULL);
    SU_CHECK_EQ(notification.kernel_id, 42ULL);
    SU_CHECK_EQ(notification.pid, 7U);
    SU_CHECK_EQ(notification.syscall.nr, __NR_mkdir);
    SU_CHECK_EQ(static_cast<int>(notification.state),
                static_cast<int>(NotifyState::Sent));

    SU_CHECK(coordinator.validate(notification.id).ok());

    const ReplyDecision decision{/*value=*/1234, /*error=*/0,
                                  /*continue_syscall=*/false};
    SU_CHECK(coordinator.reply(notification.id, decision).ok());

    const std::vector<RawReply> replies = raw->replies();
    SU_CHECK_EQ(replies.size(), 1U);
    SU_CHECK_EQ(replies[0].kernel_id, 42ULL);
    SU_CHECK_EQ(replies[0].value, 1234LL);
    SU_CHECK_EQ(replies[0].error, 0);
    SU_CHECK_EQ(replies[0].flags, 0U);
    SU_CHECK_EQ(static_cast<int>(coordinator.stateOf(notification.id)),
                static_cast<int>(NotifyState::Replied));

    // Strict duplicate reply -> ENOENT and no second kernel SEND.
    SU_CHECK_EQ(coordinator.reply(notification.id, decision).code(), ENOENT);
    SU_CHECK_EQ(coordinator.validate(notification.id).code(), ENOENT);
    SU_CHECK_EQ(raw->replies().size(), 1U);

    // Unknown library id behaves as an invalid token.
    SU_CHECK_EQ(coordinator.reply(9999, decision).code(), ENOENT);
    SU_CHECK_EQ(coordinator.validate(9999).code(), ENOENT);
    SU_CHECK_EQ(coordinator.recordCount(), 1U);
}

SU_TEST(reply_decision_rules_reject_conflicts_with_einval) {
    auto fake = std::make_unique<FakeTransport>();
    FakeTransport* raw = fake.get();
    raw->enqueue(makeIncoming(1, 1, __NR_mkdir));

    Coordinator coordinator(std::move(fake));
    Notification first;
    SU_REQUIRE(coordinator.recv(first).ok());

    // FLAG_CONTINUE combined with a nonzero errno is the forbidden conflict.
    SU_CHECK_EQ(coordinator.reply(first.id,
                                  ReplyDecision{0, EPERM, true}).code(),
                EINVAL);
    SU_CHECK_EQ(raw->replies().size(), 0U);

    // Out-of-range / negative errno values are rejected.
    SU_CHECK_EQ(coordinator.reply(first.id,
                                  ReplyDecision{0, 99999, false}).code(),
                EINVAL);
    SU_CHECK_EQ(coordinator.reply(first.id,
                                  ReplyDecision{0, -1, false}).code(),
                EINVAL);
    SU_CHECK_EQ(raw->replies().size(), 0U);

    // Rejected decisions leave the notification in SENT and retryable.
    Notification snapshot;
    SU_REQUIRE(coordinator.snapshot(first.id, snapshot));
    SU_CHECK_EQ(static_cast<int>(snapshot.state),
                static_cast<int>(NotifyState::Sent));

    // Legal CONTINUE is forwarded with the protocol flag.
    SU_CHECK(coordinator.reply(first.id, ReplyDecision{0, 0, true}).ok());
    const std::vector<RawReply> replies = raw->replies();
    SU_CHECK_EQ(replies.size(), 1U);
    SU_CHECK_EQ(replies[0].flags, kUserNotifFlagContinue);
    SU_CHECK_EQ(static_cast<int>(coordinator.stateOf(first.id)),
                static_cast<int>(NotifyState::Replied));

    // A normal errno reply is carried verbatim.
    raw->enqueue(makeIncoming(2, 2, __NR_openat));
    Notification second;
    SU_REQUIRE(coordinator.recv(second).ok());
    SU_CHECK(coordinator.reply(second.id,
                               ReplyDecision{0, EACCES, false}).ok());
    SU_CHECK_EQ(raw->replies().back().error, EACCES);
    SU_CHECK_EQ(raw->replies().back().flags, 0U);
}

SU_TEST(toctou_kill_mid_review_returns_enoent_and_blocks_ops) {
    auto fake = std::make_unique<FakeTransport>();
    FakeTransport* raw = fake.get();
    constexpr uint64_t kKernelId = 77;
    raw->enqueue(makeIncoming(kKernelId, /*pid=*/1234, __NR_mkdir));

    Coordinator coordinator(std::move(fake));
    Notification notification;
    SU_REQUIRE(coordinator.recv(notification).ok());

    // First validation during review succeeds.
    SU_CHECK(coordinator.validate(notification.id).ok());

    // The tracee is SIGKILLed (or its PID is reused) while the supervisor is
    // inspecting pointer arguments / before the sensitive injection.
    raw->killToken(kKernelId);

    // Mandatory repeated ID_VALID immediately before the sensitive operation.
    const Status recheck = coordinator.validate(notification.id);
    SU_CHECK_EQ(recheck.code(), ENOENT);
    SU_CHECK_EQ(static_cast<int>(coordinator.stateOf(notification.id)),
                static_cast<int>(NotifyState::Dead));

    // Every further control operation on the dead token is blocked.
    SU_CHECK_EQ(coordinator.reply(notification.id,
                                  ReplyDecision{0, 0, false}).code(),
                ENOENT);
    int remote_fd = -1;
    SU_CHECK_EQ(coordinator.injectFd(notification.id, /*srcfd=*/3,
                                     /*target=*/100, /*flags=*/0,
                                     /*atomic=*/true, remote_fd).code(),
                ENOENT);
    SU_CHECK_EQ(raw->addfdCalls().size(), 0U);

    const std::vector<uint64_t> validations = raw->validations();
    SU_CHECK(validations.size() >= 2U);
    SU_CHECK_EQ(validations.front(), kKernelId);

    // Terminal records can be garbage collected.
    SU_CHECK_EQ(coordinator.gcTerminal(), 1U);
    SU_CHECK_EQ(coordinator.recordCount(), 0U);
}

SU_TEST(addfd_atomic_setfd_send_builds_exact_protocol) {
    auto fake = std::make_unique<FakeTransport>();
    FakeTransport* raw = fake.get();
    raw->setAddfdResultFd(100);
    raw->enqueue(makeIncoming(55, 9, __NR_openat));

    Coordinator coordinator(std::move(fake));
    Notification notification;
    SU_REQUIRE(coordinator.recv(notification).ok());

    int remote_fd = -1;
    Status injected = coordinator.injectFd(notification.id,
                                             /*srcfd=*/5,
                                             /*target_fd=*/100,
                                             O_CLOEXEC,
                                             /*atomic_send=*/true,
                                             remote_fd);
    SU_CHECK(injected.ok());
    SU_CHECK_EQ(remote_fd, 100);
    SU_CHECK_EQ(static_cast<int>(coordinator.stateOf(notification.id)),
                static_cast<int>(NotifyState::Replied));

    const std::vector<FakeTransport::AddfdRecord> calls = raw->addfdCalls();
    SU_CHECK_EQ(calls.size(), 1U);
    const RawAddfd& request = calls[0].request;
    SU_CHECK_EQ(request.kernel_id, 55ULL);
    SU_CHECK_EQ(request.flags,
                static_cast<uint32_t>(kAddfdFlagSetFd | kAddfdFlagSend));
    SU_CHECK_EQ(request.srcfd, 5U);
    SU_CHECK_EQ(request.newfd, 100U);
    SU_CHECK_EQ(request.newfd_flags, static_cast<uint32_t>(O_CLOEXEC));

    // The atomic path already consumed the notification.
    SU_CHECK_EQ(coordinator.injectFd(notification.id, 5, 101, 0, true,
                                     remote_fd).code(),
                ENOENT);

    // Non-atomic ADDFD with SETFD leaves the record SENT; a later SEND
    // completes the lifecycle.
    raw->enqueue(makeIncoming(56, 9, __NR_openat));
    Notification second;
    SU_REQUIRE(coordinator.recv(second).ok());
    int plain_fd = -1;
    const AddfdRequest plain{/*srcfd=*/6, /*target_fd=*/200,
                              /*newfd_flags=*/0, /*atomic_send=*/false};
    SU_CHECK(coordinator.addfd(second.id, plain, plain_fd).ok());
    SU_CHECK_EQ(plain_fd, 100);
    SU_CHECK_EQ(static_cast<int>(coordinator.stateOf(second.id)),
                static_cast<int>(NotifyState::Sent));

    const std::vector<FakeTransport::AddfdRecord> calls_after =
        raw->addfdCalls();
    SU_CHECK_EQ(calls_after.size(), 2U);
    SU_CHECK_EQ(calls_after[1].request.flags, kAddfdFlagSetFd);
    SU_CHECK_EQ(calls_after[1].request.newfd, 200U);
    SU_CHECK(coordinator.reply(second.id, ReplyDecision{200, 0, false}).ok());
    SU_CHECK_EQ(static_cast<int>(coordinator.stateOf(second.id)),
                static_cast<int>(NotifyState::Replied));

    // Invalid ADDFD arguments are rejected locally with EINVAL.
    raw->enqueue(makeIncoming(57, 9, __NR_openat));
    Notification third;
    SU_REQUIRE(coordinator.recv(third).ok());
    int unused_fd = -1;
    SU_CHECK_EQ(coordinator.addfd(third.id, AddfdRequest{-1, 0, 0, false},
                                  unused_fd).code(),
                EINVAL);
    SU_CHECK_EQ(raw->addfdCalls().size(), 2U);
    SU_CHECK_EQ(coordinator.addfd(4242, AddfdRequest{1, -1, 0, false},
                                  unused_fd).code(),
                ENOENT);
}

SU_TEST(shutdown_replies_enosys_to_all_pending_and_closes) {
    auto fake = std::make_unique<FakeTransport>();
    FakeTransport* raw = fake.get();
    constexpr int kCount = 5;
    for (int i = 0; i < kCount; ++i) {
        raw->enqueue(makeIncoming(700ULL + static_cast<uint64_t>(i),
                                  static_cast<uint32_t>(300 + i),
                                  __NR_mkdir));
    }

    Coordinator coordinator(std::move(fake));
    std::vector<uint64_t> ids;
    ids.reserve(kCount);
    for (int i = 0; i < kCount; ++i) {
        Notification notification;
        SU_REQUIRE(coordinator.recv(notification).ok());
        ids.push_back(notification.id);
    }
    SU_CHECK_EQ(coordinator.pendingCount(), static_cast<size_t>(kCount));

    // One tracee dies before shutdown: its DEAD record is skipped and the
    // ENOENT cleanup is tolerated.
    raw->killToken(700);
    SU_CHECK_EQ(coordinator.validate(ids[0]).code(), ENOENT);

    SU_CHECK(coordinator.shutdown(ENOSYS).ok());

    const std::vector<RawReply> replies = raw->replies();
    SU_CHECK_EQ(replies.size(), static_cast<size_t>(kCount - 1));
    for (const RawReply& reply : replies) {
        SU_CHECK_EQ(reply.error, ENOSYS);
        SU_CHECK_EQ(reply.value, 0);
        SU_CHECK_EQ(reply.flags, 0U);
    }
    SU_CHECK(raw->listenerClosed());
    SU_CHECK_EQ(coordinator.pendingCount(), 0U);
    SU_CHECK_EQ(static_cast<int>(coordinator.stateOf(ids[0])),
                static_cast<int>(NotifyState::Dead));
    for (int i = 1; i < kCount; ++i) {
        SU_CHECK_EQ(static_cast<int>(coordinator.stateOf(ids[i])),
                    static_cast<int>(NotifyState::Replied));
    }

    // Shutdown is idempotent and never issues duplicate wake replies.
    SU_CHECK(coordinator.shutdown(ENOSYS).ok());
    SU_CHECK_EQ(raw->replies().size(), static_cast<size_t>(kCount - 1));
}

SU_TEST(concurrent_threads_drive_registry_and_transport_safely) {
    auto fake = std::make_unique<FakeTransport>();
    FakeTransport* raw = fake.get();
    constexpr int kNotifications = 64;
    constexpr int kThreads = 8;
    constexpr int kPerThread = kNotifications / kThreads;
    for (int i = 0; i < kNotifications; ++i) {
        raw->enqueue(makeIncoming(1000ULL + static_cast<uint64_t>(i),
                                  static_cast<uint32_t>(200 + i),
                                  __NR_mkdir));
    }

    Coordinator coordinator(std::move(fake));
    std::mutex ids_mutex;
    std::vector<uint64_t> library_ids;
    std::atomic<int> errors{0};

    std::vector<std::thread> threads;
    for (int thread = 0; thread < kThreads; ++thread) {
        threads.emplace_back([&] {
            for (int i = 0; i < kPerThread; ++i) {
                Notification notification;
                if (!coordinator.recv(notification).ok()) {
                    errors.fetch_add(1);
                    continue;
                }
                if (!coordinator.validate(notification.id).ok()) {
                    errors.fetch_add(1);
                    continue;
                }
                if (!coordinator.reply(notification.id,
                                       ReplyDecision{0, 0, false}).ok()) {
                    errors.fetch_add(1);
                    continue;
                }
                std::lock_guard<std::mutex> lock(ids_mutex);
                library_ids.push_back(notification.id);
            }
        });
    }
    for (std::thread& thread : threads) {
        thread.join();
    }

    SU_CHECK_EQ(errors.load(), 0);
    SU_CHECK_EQ(library_ids.size(), static_cast<size_t>(kNotifications));
    std::sort(library_ids.begin(), library_ids.end());
    for (int i = 0; i < kNotifications; ++i) {
        SU_CHECK_EQ(library_ids[i], static_cast<uint64_t>(i + 1));
    }

    SU_CHECK_EQ(coordinator.recordCount(),
                static_cast<size_t>(kNotifications));
    SU_CHECK_EQ(coordinator.pendingCount(), 0U);
    for (uint64_t id = 1; id <= static_cast<uint64_t>(kNotifications); ++id) {
        SU_CHECK_EQ(static_cast<int>(coordinator.stateOf(id)),
                    static_cast<int>(NotifyState::Replied));
    }

    const std::vector<RawReply> replies = raw->replies();
    SU_CHECK_EQ(replies.size(), static_cast<size_t>(kNotifications));
    std::vector<uint64_t> kernel_ids;
    kernel_ids.reserve(replies.size());
    for (const RawReply& reply : replies) {
        kernel_ids.push_back(reply.kernel_id);
    }
    std::sort(kernel_ids.begin(), kernel_ids.end());
    SU_CHECK(std::adjacent_find(kernel_ids.begin(), kernel_ids.end()) ==
             kernel_ids.end());
    SU_CHECK_EQ(kernel_ids.front(), 1000ULL);
    SU_CHECK_EQ(kernel_ids.back(), 1000ULL + kNotifications - 1);
}

SU_TEST(close_listener_release_terminates_pending_and_closes) {
    auto fake = std::make_unique<FakeTransport>();
    FakeTransport* raw = fake.get();
    raw->enqueue(makeIncoming(900, 1, __NR_mkdir));
    raw->enqueue(makeIncoming(901, 2, __NR_mkdir));

    Coordinator coordinator(std::move(fake));
    Notification first;
    Notification second;
    SU_REQUIRE(coordinator.recv(first).ok());
    SU_REQUIRE(coordinator.recv(second).ok());
    SU_CHECK_EQ(coordinator.pendingCount(), 2U);

    SU_CHECK(coordinator.closeListenerRelease().ok());
    SU_CHECK(raw->listenerClosed());
    SU_CHECK_EQ(coordinator.pendingCount(), 0U);
    SU_CHECK_EQ(static_cast<int>(coordinator.stateOf(first.id)),
                static_cast<int>(NotifyState::Dead));
    SU_CHECK_EQ(static_cast<int>(coordinator.stateOf(second.id)),
                static_cast<int>(NotifyState::Dead));

    // Idempotent and does not issue SEND replies during release.
    SU_CHECK(coordinator.closeListenerRelease().ok());
    SU_CHECK_EQ(raw->replies().size(), 0U);
}

SU_TEST_MAIN()
