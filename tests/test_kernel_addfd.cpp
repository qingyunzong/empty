// Real-kernel concurrency coverage: N Tracee processes concurrently trigger
// a trapped openat(); a multi-worker Supervisor runs the library state machine
// and performs SECCOMP_IOCTL_NOTIF_ADDFD with SETFD|SEND in a single atomic
// call, injecting a pre-opened source fd at a per-Tracee target number and
// waking each Tracee so its openat() returns exactly that fd with the
// expected file contents.

#include "test_framework.hpp"
#include "test_util.hpp"

#include "seccomp_unotify/seccomp_unotify.hpp"

#include <fcntl.h>
#include <sys/wait.h>

#include <atomic>
#include <algorithm>
#include <cstdio>
#include <cerrno>
#include <cstring>
#include <mutex>
#include <string>
#include <sys/syscall.h>
#include <vector>

using namespace seccomp_unotify;
using namespace su_test;

namespace {

constexpr int kTraceeCount = 12;
constexpr int kWorkerCount = 4;
constexpr uint64_t kIndexTagBase = 0xA000ULL;
constexpr int kTargetFdBase = 300;

struct HandlerOutcome {
    Status status;
    int remote_fd = -1;
    bool validated = false;
};

} // namespace

SU_TEST(kernel_concurrent_multi_tracee_atomic_addfd_send) {
    if (!userNotifSupported()) {
        std::printf("SKIP: SECCOMP_RET_USER_NOTIF is not available\n");
        return;
    }

    TempDir temp_dir;
    SU_REQUIRE(temp_dir.valid());
    setNoNewPrivs();

    // Open all source files and fds BEFORE installing the openat filter so
    // the supervisor itself never issues a trapped openat afterwards.
    std::vector<std::string> source_paths(static_cast<size_t>(kTraceeCount));
    std::vector<int> source_fds(static_cast<size_t>(kTraceeCount), -1);
    std::vector<std::string> expected_payloads(
        static_cast<size_t>(kTraceeCount));
    for (int i = 0; i < kTraceeCount; ++i) {
        source_paths[static_cast<size_t>(i)] =
            temp_dir.file("source_" + std::to_string(i) + ".txt");
        expected_payloads[static_cast<size_t>(i)] =
            "PAYLOAD-" + std::to_string(i) + "\n";
        const int fd = ::open(source_paths[static_cast<size_t>(i)].c_str(),
                              O_CREAT | O_RDWR | O_TRUNC, 0644);
        SU_REQUIRE(fd >= 0);
        const std::string& payload = expected_payloads[static_cast<size_t>(i)];
        SU_REQUIRE(writeAll(fd, payload.data(), payload.size()));
        SU_REQUIRE(::lseek(fd, 0, SEEK_SET) == 0);
        source_fds[static_cast<size_t>(i)] = fd;
    }

    Pipe result_pipe;
    SU_REQUIRE(result_pipe.read_fd >= 0);

    int listener_fd = -1;
    SU_REQUIRE(installUserNotifListener({__NR_openat}, listener_fd).ok());

    std::vector<HandlerOutcome> outcomes(static_cast<size_t>(kTraceeCount));
    std::mutex outcomes_mutex;
    std::atomic<int> active_handlers{0};
    std::atomic<int> max_active_handlers{0};
    std::atomic<int> handler_errors{0};

    SupervisorConfig config;
    config.worker_threads = static_cast<unsigned int>(kWorkerCount);
    config.recv_poll_timeout_ms = 25;

    Supervisor supervisor(
        std::make_unique<RealUnotifyTransport>(listener_fd), config);

    supervisor.setHandler([&](HandlerContext& context) {
        // The Tracee encodes its index in openat()'s mode register (args[3]);
        // this is race-free with respect to fork/PID bookkeeping and exercises
        // capture of the syscall argument registers.
        const uint64_t tag = context.syscall().args[3];
        if (tag < kIndexTagBase ||
            tag >= kIndexTagBase + static_cast<uint64_t>(kTraceeCount)) {
            handler_errors.fetch_add(1);
            return;
        }
        const int index = static_cast<int>(tag - kIndexTagBase);

        const int active = active_handlers.fetch_add(1, std::memory_order_acq_rel) + 1;
        int previous_max = max_active_handlers.load(std::memory_order_acquire);
        while (active > previous_max &&
               !max_active_handlers.compare_exchange_weak(
                   previous_max, active, std::memory_order_acq_rel,
                   std::memory_order_acquire)) {
        }
        // Hold the review window briefly so worker overlap is observable.
        ::usleep(4000);
        active_handlers.fetch_sub(1, std::memory_order_acq_rel);

        // TOCTOU re-validation before the sensitive FD injection.
        Status valid = context.validateAlive();
        if (!valid.ok()) {
            handler_errors.fetch_add(1);
            std::lock_guard<std::mutex> lock(outcomes_mutex);
            outcomes[static_cast<size_t>(index)].status = valid;
            return;
        }

        const int target_fd = kTargetFdBase + index;
        int remote_fd = -1;
        Status injected = context.injectFdAtomic(
            source_fds[static_cast<size_t>(index)], target_fd, O_CLOEXEC,
            remote_fd);

        std::lock_guard<std::mutex> lock(outcomes_mutex);
        HandlerOutcome& outcome = outcomes[static_cast<size_t>(index)];
        outcome.status = injected;
        outcome.remote_fd = remote_fd;
        outcome.validated = true;
        if (!injected.ok() || remote_fd != target_fd) {
            handler_errors.fetch_add(1);
        }
    });

    SU_REQUIRE(supervisor.start().ok());

    std::vector<pid_t> tracee_pids(static_cast<size_t>(kTraceeCount), -1);
    for (int i = 0; i < kTraceeCount; ++i) {
        const pid_t pid = ::fork();
        SU_REQUIRE(pid >= 0);
        if (pid == 0) {
            ::close(listener_fd);
            result_pipe.closeRead();

            errno = 0;
            const long open_result = ::syscall(
                SYS_openat, static_cast<long>(AT_FDCWD),
                source_paths[static_cast<size_t>(i)].c_str(),
                static_cast<long>(O_RDONLY),
                static_cast<long>(kIndexTagBase +
                                 static_cast<uint64_t>(i)));
            const int open_errno = errno;

            char content[64] = {};
            int read_count = 0;
            if (open_result >= 0) {
                read_count = static_cast<int>(
                    ::read(static_cast<int>(open_result), content,
                           sizeof(content) - 1));
            }
            for (int c = 0; c < read_count; ++c) {
                if (content[c] == '\n') {
                    content[c] = '|';
                }
            }

            char line[256];
            const int length = std::snprintf(
                line, sizeof(line), "R %d %ld %d %d %.*s\n", i, open_result,
                open_errno, read_count, read_count, content);
            if (length > 0) {
                writeAll(result_pipe.write_fd, line,
                         static_cast<std::size_t>(length));
            }
            _exit(0);
        }
        tracee_pids[static_cast<size_t>(i)] = pid;
    }
    result_pipe.closeWrite();

    // Collect every Tracee result line.
    LineReader reader(result_pipe.read_fd);
    struct TraceeResult {
        int index = -1;
        long fd = -1;
        int error = -1;
        int read_count = 0;
        std::string content;
    };
    std::vector<TraceeResult> tracee_results;
    tracee_results.reserve(kTraceeCount);
    for (int i = 0; i < kTraceeCount; ++i) {
        std::string line;
        SU_REQUIRE(reader.next(line, 25000));
        TraceeResult result;
        char content_buffer[64] = {};
        int parsed = std::sscanf(line.c_str(), "R %d %ld %d %d %63s",
                                 &result.index, &result.fd, &result.error,
                                 &result.read_count, content_buffer);
        SU_CHECK_EQ(parsed, 5);
        result.content = content_buffer;
        tracee_results.push_back(result);
    }

    SU_CHECK(supervisor.waitForHandled(kTraceeCount, 30000));
    supervisor.stop();

    for (pid_t pid : tracee_pids) {
        int status = 0;
        const bool reaped = reapChild(pid, 5000, status);
        SU_CHECK(reaped);
        if (reaped) {
            SU_CHECK(WIFEXITED(status));
            SU_CHECK_EQ(WEXITSTATUS(status), 0);
        }
    }
    result_pipe.closeRead();

    // Every Tracee observed the atomically injected target fd and payload.
    std::vector<bool> seen_index(static_cast<size_t>(kTraceeCount), false);
    for (const TraceeResult& result : tracee_results) {
        SU_CHECK(result.index >= 0 && result.index < kTraceeCount);
        if (result.index >= 0 && result.index < kTraceeCount) {
            SU_CHECK(!seen_index[static_cast<size_t>(result.index)]);
            seen_index[static_cast<size_t>(result.index)] = true;
            const int expected_fd = kTargetFdBase + result.index;
            SU_CHECK_EQ(result.fd, static_cast<long>(expected_fd));
            SU_CHECK_EQ(result.error, 0);
            const std::string expected =
                expected_payloads[static_cast<size_t>(result.index)];
            std::string sanitized = expected;
            for (char& c : sanitized) {
                if (c == '\n') {
                    c = '|';
                }
            }
            SU_CHECK_EQ(result.read_count, static_cast<int>(expected.size()));
            SU_CHECK(result.content == sanitized);
        }
    }
    for (bool seen : seen_index) {
        SU_CHECK(seen);
    }

    // Handler-side outcomes and coordinator lifecycle.
    SU_CHECK_EQ(handler_errors.load(), 0);
    for (int i = 0; i < kTraceeCount; ++i) {
        std::lock_guard<std::mutex> lock(outcomes_mutex);
        const HandlerOutcome& outcome = outcomes[static_cast<size_t>(i)];
        SU_CHECK(outcome.status.ok());
        SU_CHECK(outcome.validated);
        SU_CHECK_EQ(outcome.remote_fd, kTargetFdBase + i);
    }

    const Coordinator& coordinator = supervisor.coordinator();
    SU_CHECK_EQ(coordinator.recordCount(),
                static_cast<size_t>(kTraceeCount));
    SU_CHECK_EQ(coordinator.pendingCount(), 0U);
    std::vector<uint64_t> library_ids;
    library_ids.reserve(kTraceeCount);
    for (uint64_t id = 1; id <= static_cast<uint64_t>(kTraceeCount); ++id) {
        Notification snapshot;
        SU_REQUIRE(coordinator.snapshot(id, snapshot));
        SU_CHECK_EQ(static_cast<int>(snapshot.state),
                    static_cast<int>(NotifyState::Replied));
        library_ids.push_back(snapshot.id);
    }
    std::sort(library_ids.begin(), library_ids.end());
    for (int i = 0; i < kTraceeCount; ++i) {
        SU_CHECK_EQ(library_ids[static_cast<size_t>(i)],
                    static_cast<uint64_t>(i + 1));
    }

    // Genuine worker-thread overlap occurred.
    SU_CHECK(max_active_handlers.load() >= 2);
    std::printf("  max concurrent handlers observed: %d / %d workers\n",
                max_active_handlers.load(), kWorkerCount);

    for (int fd : source_fds) {
        if (fd >= 0) {
            ::close(fd);
        }
    }
}

SU_TEST_MAIN()
