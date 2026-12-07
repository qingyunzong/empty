// Minimal embeddable usage of the seccomp_unotify library.
//
// The supervisor installs a USER_NOTIF filter for mkdir(2), runs a small
// threaded scheduler, and emulates a successful mkdir() for the forked
// Tracee after a TOCTOU ID_VALID re-check. The same HandlerContext API
// supports replyError(), continueSyscall() and injectFdAtomic() for real
// container-runtime policies.

#include "seccomp_unotify/seccomp_unotify.hpp"

#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <string>

using namespace seccomp_unotify;

int main() {
    if (!userNotifSupported()) {
        std::printf("seccomp user-notification is not supported on this kernel\n");
        return 2;
    }

    const char* temporary = std::getenv("TMPDIR");
    const std::string directory = (temporary != nullptr && *temporary != '\0')
                                      ? std::string(temporary)
                                      : std::string("/tmp");
    const std::string target_path = directory + "/su_supervisor_demo_mkdir";

    int listener_fd = -1;
    Status install_status =
        installUserNotifListener({__NR_mkdir}, listener_fd);
    if (!install_status.ok()) {
        std::printf("installUserNotifListener failed: %s\n",
                    install_status.message().c_str());
        return 3;
    }

    SupervisorConfig config;
    config.worker_threads = 2;
    config.recv_poll_timeout_ms = 25;

    Supervisor supervisor(
        std::make_unique<RealUnotifyTransport>(listener_fd), config);
    std::atomic<int> reviewed{0};

    supervisor.setHandler([&](HandlerContext& context) {
        // Mandatory TOCTOU re-validation before any sensitive decision.
        if (!context.validateAlive().ok()) {
            return;
        }

        // Emulate mkdir() success: SEND { val = 0, error = 0 }.
        // A real runtime would instead inspect the syscall arguments,
        // inject FDs with injectFdAtomic(), replyError(EPERM), or call
        // continueSyscall() after its policy review.
        Status reply_status = context.reply(/*value=*/0, /*error=*/0);
        if (reply_status.ok()) {
            reviewed.fetch_add(1, std::memory_order_relaxed);
        }
    });

    Status start_status = supervisor.start();
    if (!start_status.ok()) {
        std::printf("Supervisor::start failed: %s\n",
                    start_status.message().c_str());
        return 4;
    }

    const pid_t tracee = ::fork();
    if (tracee == 0) {
        ::close(listener_fd);
        errno = 0;
        const int result = ::mkdir(target_path.c_str(), 0755);
        const int saved_errno = errno;
        std::printf("tracee: mkdir(\"%s\") -> %d (errno=%d)\n",
                    target_path.c_str(), result, saved_errno);
        std::fflush(stdout);
        _exit(0);
    }

    supervisor.waitForHandled(/*target=*/1, /*timeout_ms=*/10000);
    supervisor.stop();

    int wait_status = 0;
    ::waitpid(tracee, &wait_status, 0);

    std::printf("supervisor: reviewed %d notification(s); demo completed\n",
                reviewed.load(std::memory_order_relaxed));
    return reviewed.load() == 1 ? 0 : 5;
}
