// Real-kernel coverage for disconnect cleanup at the listen-handle boundary:
// K Tracees are blocked inside trapped mkdir() calls while the Supervisor
// holds the only listener reference. The library closes the listener through
// Coordinator::closeListenerRelease(); the kernel releases every suspended
// notification on the last close and wakes each Tracee with -ENOSYS, so no
// Tracee can remain stuck. The explicit SECCOMP_IOCTL_NOTIF_SEND(ENOSYS)
// state-machine mapping is covered deterministically by the FakeTransport
// unit test shutdown_replies_enosys_to_all_pending_and_closes.

#include "test_framework.hpp"
#include "test_util.hpp"

#include "seccomp_unotify/seccomp_unotify.hpp"

#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>

#include <cstdio>
#include <set>
#include <string>
#include <vector>

using namespace seccomp_unotify;
using namespace su_test;

namespace {

constexpr int kTraceeCount = 5;

} // namespace

SU_TEST(kernel_close_listener_releases_all_pending_with_enosys) {
    if (!userNotifSupported()) {
        std::printf("SKIP: SECCOMP_RET_USER_NOTIF is not available\n");
        return;
    }

    TempDir temp_dir;
    SU_REQUIRE(temp_dir.valid());
    setNoNewPrivs();

    Pipe result_pipe;
    SU_REQUIRE(result_pipe.read_fd >= 0);

    int listener_fd = -1;
    SU_REQUIRE(installUserNotifListener({__NR_mkdir}, listener_fd).ok());

    std::vector<pid_t> tracee_pids(static_cast<size_t>(kTraceeCount), -1);
    for (int i = 0; i < kTraceeCount; ++i) {
        const pid_t pid = ::fork();
        SU_REQUIRE(pid >= 0);
        if (pid == 0) {
            ::close(listener_fd);
            result_pipe.closeRead();

            const std::string path =
                temp_dir.file("shutdown_target_" + std::to_string(i));
            const int result = ::mkdir(path.c_str(), 0755);
            const int saved_errno = errno;
            writeLine(result_pipe.write_fd, "R %d %d %d\n", i, result,
                      saved_errno);
            _exit(0);
        }
        tracee_pids[static_cast<size_t>(i)] = pid;
    }
    result_pipe.closeWrite();

    const std::set<pid_t> expected_pids(tracee_pids.begin(),
                                        tracee_pids.end());
    std::set<uint32_t> observed_pids;
    {
        Coordinator coordinator(
            std::make_unique<RealUnotifyTransport>(listener_fd));

        for (int i = 0; i < kTraceeCount; ++i) {
            Notification notification;
            SU_REQUIRE(coordinator.recv(notification).ok());
            SU_CHECK_EQ(notification.syscall.nr, __NR_mkdir);
            SU_CHECK(expected_pids.count(
                        static_cast<pid_t>(notification.pid)) == 1);
            SU_CHECK(observed_pids.insert(notification.pid).second);
        }
        SU_CHECK_EQ(coordinator.pendingCount(),
                    static_cast<size_t>(kTraceeCount));

        // Close the listen handle: the kernel wakes all pending Tracees with
        // -ENOSYS and the library moves the records to DEAD.
        SU_CHECK(coordinator.closeListenerRelease().ok());
        SU_CHECK_EQ(coordinator.pendingCount(), 0U);
        for (uint64_t id = 1; id <= static_cast<uint64_t>(kTraceeCount); ++id) {
            Notification snapshot;
            SU_REQUIRE(coordinator.snapshot(id, snapshot));
            SU_CHECK_EQ(static_cast<int>(snapshot.state),
                        static_cast<int>(NotifyState::Dead));
        }
    }

    LineReader reader(result_pipe.read_fd);
    std::vector<bool> seen(static_cast<size_t>(kTraceeCount), false);
    for (int i = 0; i < kTraceeCount; ++i) {
        std::string line;
        SU_REQUIRE(reader.next(line, 15000));
        int index = -1;
        int result = 0;
        int error = 0;
        const int parsed = std::sscanf(line.c_str(), "R %d %d %d", &index,
                                       &result, &error);
        SU_CHECK_EQ(parsed, 3);
        SU_CHECK(index >= 0 && index < kTraceeCount);
        if (index >= 0 && index < kTraceeCount) {
            SU_CHECK(!seen[static_cast<size_t>(index)]);
            seen[static_cast<size_t>(index)] = true;
            SU_CHECK_EQ(result, -1);
            SU_CHECK_EQ(error, ENOSYS);
        }
    }
    for (bool was_seen : seen) {
        SU_CHECK(was_seen);
    }
    result_pipe.closeRead();

    for (pid_t pid : tracee_pids) {
        int status = 0;
        const bool reaped = reapChild(pid, 5000, status);
        SU_CHECK(reaped);
        if (reaped) {
            SU_CHECK(WIFEXITED(status));
            SU_CHECK_EQ(WEXITSTATUS(status), 0);
        }
    }
}

SU_TEST_MAIN()
