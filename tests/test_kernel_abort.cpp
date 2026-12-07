// Real-kernel coverage for Supervisor abnormal termination:
// A dedicated Supervisor process installs the unotify listener and spawns K
// Tracee grandchildren (each drops its inherited listener reference). After
// the Supervisor has RECV'd all K notifications it is killed with SIGKILL
// without running any cleanup. The kernel closes the sole listener reference
// and releases every suspended Tracee with -ENOSYS; the test verifies all K
// Tracees wake (no permanent hang) and are reaped via a subreaper.

#include "test_framework.hpp"
#include "test_util.hpp"

#include "seccomp_unotify/seccomp_unotify.hpp"

#include <signal.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>

#include <cstdio>
#include <sstream>
#include <string>
#include <vector>

using namespace seccomp_unotify;
using namespace su_test;

namespace {

constexpr int kTraceeCount = 4;

} // namespace

SU_TEST(kernel_supervisor_abnormal_exit_wakes_all_without_hang) {
    if (!userNotifSupported()) {
        std::printf("SKIP: SECCOMP_RET_USER_NOTIF is not available\n");
        return;
    }

    TempDir temp_dir;
    SU_REQUIRE(temp_dir.valid());
    setNoNewPrivs();
    // The test process becomes a subreaper so orphaned Tracee grandchildren
    // (whose parent Supervisor is SIGKILLed) reparent to this test for reap.
    setSubreaper();

    Pipe control_pipe;   // Supervisor -> parent: READY/FAIL line
    Pipe gate_pipe;      // parent -> Supervisor: one byte = die now
    Pipe result_pipe;   // Tracees -> parent: per-Tracee result line
    SU_REQUIRE(control_pipe.read_fd >= 0 && gate_pipe.write_fd >= 0 &&
               result_pipe.read_fd >= 0);

    const pid_t supervisor_pid = ::fork();
    SU_REQUIRE(supervisor_pid >= 0);

    if (supervisor_pid == 0) {
        // ---------------- Supervisor process ----------------
        control_pipe.closeRead();
        gate_pipe.closeWrite();
        result_pipe.closeRead();

        int listener_fd = -1;
        Status install_status =
            installUserNotifListener({__NR_mkdir}, listener_fd);
        if (!install_status.ok()) {
            writeLine(control_pipe.write_fd, "FAIL install %d %s\n",
                      install_status.code(),
                      install_status.message().c_str());
            _exit(2);
        }

        std::vector<pid_t> tracee_pids;
        tracee_pids.reserve(kTraceeCount);
        for (int i = 0; i < kTraceeCount; ++i) {
            const pid_t tracee = ::fork();
            if (tracee == 0) {
                // ---------------- Tracee grandchild ----------------
                control_pipe.closeRead();
                control_pipe.closeWrite();
                gate_pipe.closeRead();
                gate_pipe.closeWrite();
                result_pipe.closeRead();
                ::close(listener_fd);

                const std::string path =
                    temp_dir.file("abort_target_" + std::to_string(i));
                const int result = ::mkdir(path.c_str(), 0755);
                const int saved_errno = errno;
                writeLine(result_pipe.write_fd, "R %d %d %d\n", i, result,
                          saved_errno);
                _exit(0);
            }
            if (tracee < 0) {
                writeLine(control_pipe.write_fd, "FAIL fork tracee\n");
                _exit(3);
            }
            tracee_pids.push_back(tracee);
        }

        // Drive the real library for RECV. The Coordinator is heap-allocated
        // and intentionally never destroyed: SIGKILL skips all cleanup so the
        // test exercises the kernel-level disconnect backstop.
        auto* coordinator = new Coordinator(
            std::make_unique<RealUnotifyTransport>(listener_fd));
        for (int i = 0; i < kTraceeCount; ++i) {
            Notification notification;
            Status recv_status = coordinator->recv(notification);
            if (!recv_status.ok()) {
                writeLine(control_pipe.write_fd, "FAIL recv %d\n",
                          recv_status.code());
                _exit(4);
            }
        }

        std::ostringstream ready;
        ready << "READY " << kTraceeCount;
        for (pid_t tracee : tracee_pids) {
            ready << ' ' << static_cast<long long>(tracee);
        }
        ready << '\n';
        const std::string ready_message = ready.str();
        if (!writeAll(control_pipe.write_fd, ready_message.data(),
                      ready_message.size())) {
            _exit(5);
        }

        char gate_byte = 0;
        const ssize_t gate_read =
            ::read(gate_pipe.read_fd, &gate_byte, 1);
        if (gate_read != 1) {
            _exit(6);
        }

        // Abnormal exit: no Coordinator::shutdown(), no close() of the
        // listener from userspace; the kernel releases the descriptor.
        ::kill(::getpid(), SIGKILL);
        _exit(9);
    }

    // ---------------- Test parent / orchestrator ----------------
    control_pipe.closeWrite();
    gate_pipe.closeRead();
    result_pipe.closeWrite();

    std::string control_line;
    LineReader control_reader(control_pipe.read_fd);
    SU_REQUIRE(control_reader.next(control_line, 20000));

    if (control_line.rfind("FAIL", 0) == 0) {
        SU_CHECK(false);
        std::printf("  supervisor failure: %s\n", control_line.c_str());
        ::kill(supervisor_pid, SIGKILL);
        int status = 0;
        ::waitpid(supervisor_pid, &status, 0);
        control_pipe.closeRead();
        gate_pipe.closeWrite();
        result_pipe.closeRead();
        return;
    }

    SU_CHECK(control_line.rfind("READY", 0) == 0);

    std::istringstream parser(control_line);
    std::string tag;
    int reported_count = 0;
    SU_REQUIRE(parser >> tag >> reported_count);
    SU_CHECK(tag == "READY");
    SU_CHECK_EQ(reported_count, kTraceeCount);

    std::vector<pid_t> tracee_pids;
    tracee_pids.reserve(kTraceeCount);
    for (int i = 0; i < kTraceeCount; ++i) {
        long long pid_value = 0;
        SU_REQUIRE(parser >> pid_value);
        tracee_pids.push_back(static_cast<pid_t>(pid_value));
    }

    // Tell the supervisor to die abnormally.
    const char gate_byte = 'g';
    SU_REQUIRE(writeAll(gate_pipe.write_fd, &gate_byte, 1));

    int supervisor_status = 0;
    const bool supervisor_reaped =
        reapChild(supervisor_pid, 15000, supervisor_status);
    SU_REQUIRE(supervisor_reaped);
    SU_CHECK(WIFSIGNALED(supervisor_status));
    SU_CHECK_EQ(WTERMSIG(supervisor_status), static_cast<int>(SIGKILL));

    // The kernel must wake every suspended Tracee with ENOSYS when the sole
    // listener reference disappears with the supervisor.
    LineReader result_reader(result_pipe.read_fd);
    std::vector<bool> seen(static_cast<size_t>(kTraceeCount), false);
    for (int i = 0; i < kTraceeCount; ++i) {
        std::string line;
        SU_REQUIRE(result_reader.next(line, 20000));
        int index = -1;
        int result = 0;
        int error = 0;
        const int parsed =
            std::sscanf(line.c_str(), "R %d %d %d", &index, &result, &error);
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

    // Tracees exit after reporting; as subreaper the test reaps them.
    for (pid_t tracee : tracee_pids) {
        int status = 0;
        const bool reaped = reapChild(tracee, 8000, status);
        SU_CHECK(reaped);
        if (reaped) {
            SU_CHECK(WIFEXITED(status));
            SU_CHECK_EQ(WEXITSTATUS(status), 0);
        }
    }

    control_pipe.closeRead();
    gate_pipe.closeWrite();
    result_pipe.closeRead();
}

SU_TEST_MAIN()
