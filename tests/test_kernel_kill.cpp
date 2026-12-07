// Real-kernel coverage (Linux 5.0+ seccomp user-notification):
// A Tracee is suspended inside a trapped mkdir() while the Supervisor is
// reviewing the notification. The Tracee is SIGKILLed mid-review; the library
// re-runs SECCOMP_IOCTL_NOTIF_ID_VALID and must observe ENOENT, move the
// notification to DEAD and reject every further control operation.

#include "test_framework.hpp"
#include "test_util.hpp"

#include "seccomp_unotify/seccomp_unotify.hpp"

#include <signal.h>
#include <sys/syscall.h>
#include <sys/stat.h>

#include <cstdio>
#include <cstring>

using namespace seccomp_unotify;
using namespace su_test;

SU_TEST(kernel_tracee_sigkill_mid_review_id_valid_returns_enoent) {
    if (!userNotifSupported()) {
        std::printf("SKIP: SECCOMP_RET_USER_NOTIF is not available\n");
        return;
    }

    TempDir temp_dir;
    SU_REQUIRE(temp_dir.valid());
    setNoNewPrivs();

    Pipe result_pipe;
    SU_REQUIRE(result_pipe.read_fd >= 0 && result_pipe.write_fd >= 0);

    int listener_fd = -1;
    Status install_status =
        installUserNotifListener({__NR_mkdir}, listener_fd);
    SU_REQUIRE(install_status.ok());
    SU_CHECK(listener_fd >= 0);

    const std::string target_directory = temp_dir.file("killed_tracee_dir");

    const pid_t tracee = ::fork();
    SU_REQUIRE(tracee >= 0);
    if (tracee == 0) {
        // The tracee does not need the listener: drop its inherited reference
        // so the supervisor is the sole owner of the listener descriptor.
        ::close(listener_fd);
        result_pipe.closeRead();

        const int mkdir_result = ::mkdir(target_directory.c_str(), 0755);
        const int saved_errno = errno;
        writeLine(result_pipe.write_fd, "MKDIR %d %d\n", mkdir_result,
                  saved_errno);
        _exit(0);
    }
    result_pipe.closeWrite();

    {
        Coordinator coordinator(
            std::make_unique<RealUnotifyTransport>(listener_fd));

        Notification notification;
        Status recv_status = coordinator.recv(notification);
        SU_REQUIRE(recv_status.ok());
        SU_CHECK_EQ(notification.syscall.nr, __NR_mkdir);
        SU_CHECK_EQ(notification.pid, static_cast<uint32_t>(tracee));
        SU_CHECK(notification.kernel_id != 0);
        SU_CHECK_EQ(notification.id, 1ULL);
        SU_CHECK_EQ(static_cast<int>(notification.state),
                    static_cast<int>(NotifyState::Sent));

        // Token is valid while the tracee is alive and suspended.
        SU_CHECK(coordinator.validate(notification.id).ok());

        // External kill during the supervisor review window.
        SU_CHECK_EQ(::kill(tracee, SIGKILL), 0);
        int wait_status = 0;
        SU_CHECK_EQ(::waitpid(tracee, &wait_status, 0), tracee);
        SU_CHECK(WIFSIGNALED(wait_status));
        SU_CHECK_EQ(WTERMSIG(wait_status), static_cast<int>(SIGKILL));

        // Poll ID_VALID until the kernel publishes the death (bounded; the
        // first check after reaping normally already returns ENOENT).
        Status death_check;
        bool observed_enoent = false;
        for (int attempt = 0; attempt < 100; ++attempt) {
            death_check = coordinator.validate(notification.id);
            if (death_check.code() == ENOENT) {
                observed_enoent = true;
                break;
            }
            ::usleep(20000);
        }
        SU_CHECK(observed_enoent);
        SU_CHECK_EQ(death_check.code(), ENOENT);
        SU_CHECK_EQ(static_cast<int>(coordinator.stateOf(notification.id)),
                    static_cast<int>(NotifyState::Dead));

        // Duplicate/late SEND and ADDFD against the dead token are rejected.
        SU_CHECK_EQ(coordinator.reply(notification.id,
                                      ReplyDecision{0, 0, false}).code(),
                    ENOENT);
        int injected_fd = -1;
        SU_CHECK_EQ(coordinator.injectFd(notification.id, /*srcfd=*/0,
                                         /*target_fd=*/100, /*flags=*/0,
                                         /*atomic_send=*/true,
                                         injected_fd).code(),
                    ENOENT);
    }

    // The killed tracee never executed mkdir() to completion: no directory.
    struct stat directory_stat;
    const int stat_result = ::stat(target_directory.c_str(), &directory_stat);
    SU_CHECK(stat_result < 0);
    SU_CHECK_EQ(errno, ENOENT);

    // The tracee was killed inside the trapped syscall, so it never emitted
    // its result line; the pipe reaches EOF.
    std::string line;
    LineReader reader(result_pipe.read_fd);
    SU_CHECK(!reader.next(line, 2000));
    result_pipe.closeRead();
}

SU_TEST_MAIN()
