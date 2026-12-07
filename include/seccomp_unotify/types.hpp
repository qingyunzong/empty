#pragma once

#include <array>
#include <cerrno>
#include <chrono>
#include <cstdint>

namespace seccomp_unotify {

// Protocol constants mirrored from <linux/seccomp.h>. Keeping them here lets
// the state machine compile and be unit tested without Linux UAPI headers.
constexpr uint32_t kSecCompRetUserNotif = 0x7fc00000U;

// struct seccomp_notif_resp::flags
constexpr uint32_t kUserNotifFlagContinue = (1U << 0);

// struct seccomp_notif_addfd::flags
constexpr uint32_t kAddfdFlagSetFd = (1U << 0);
constexpr uint32_t kAddfdFlagSend = (1U << 1);

// Upper bound of a valid kernel errno (MAX_ERRNO on Linux).
constexpr int kMaxErrno = 4095;

// Errno returned to suspended tracees during disconnect cleanup.
constexpr int kDisconnectWakeErrno = ENOSYS;

// Full notification lifecycle required by the task:
//
//   INIT -> SENT -> REPLIED
//                  \-> DEAD
//
// INIT    : record allocated with a library-unique id.
// SENT    : SECCOMP_IOCTL_NOTIF_RECV completed; the tracee kernel thread is
//           suspended and only this state accepts VALID/SEND/ADDFD.
// REPLIED : a SEND (or ADDFD+SEND) completed; terminal.
// DEAD    : the kernel token is invalid (tracee SIGKILLed, PID reuse or
//           listener released); terminal.
enum class NotifyState : uint8_t {
    Init = 0,
    Sent = 1,
    Replied = 2,
    Dead = 3,
};

const char* toString(NotifyState state) noexcept;

// Pure lifecycle edge table. Returns true only for the edges of the graph
// above. Terminal states have no outgoing edge.
bool canTransition(NotifyState from, NotifyState to) noexcept;

// Applies an edge in place. Returns false and leaves `state` untouched when
// the edge is illegal (e.g. double reply, operating on DEAD).
bool advanceState(NotifyState& state, NotifyState target) noexcept;

// Subset of struct seccomp_data captured from struct seccomp_notif.
struct SyscallInfo {
    int nr = 0;
    uint32_t arch = 0;
    uint64_t instruction_pointer = 0;
    std::array<uint64_t, 6> args{};
};

// One intercepted syscall notification. `id` is the library-allocated global
// monotonic 64-bit handle used by the scheduler/state machine; `kernel_id` is
// the opaque token delivered by the kernel (seccomp_notif.id) and is passed
// to ID_VALID/SEND/ADDFD.
struct Notification {
    uint64_t id = 0;
    uint64_t kernel_id = 0;
    uint32_t pid = 0;
    uint32_t flags = 0;
    SyscallInfo syscall;
    NotifyState state = NotifyState::Init;
    std::chrono::steady_clock::time_point created_at{};
    std::chrono::steady_clock::time_point sent_at{};
    std::chrono::steady_clock::time_point finished_at{};
};

// Decision for SECCOMP_IOCTL_NOTIF_SEND.
//  - value/error emulate the syscall result when continue_syscall is false.
//  - continue_syscall sets SECCOMP_USER_NOTIF_FLAG_CONTINUE and asks the
//    kernel to execute the original syscall; it must not carry a nonzero
//    error (the library rejects that combination with EINVAL).
struct ReplyDecision {
    int64_t value = 0;
    int error = 0;
    bool continue_syscall = false;
};

// Request for SECCOMP_IOCTL_NOTIF_ADDFD.
//  - srcfd        : fd in the supervisor process to duplicate.
//  - target_fd >=0 : add SECCOMP_ADDFD_FLAG_SETFD and force the remote fd.
//  - newfd_flags  : O_CLOEXEC / O_DIRECTORY ... applied to the remote fd.
//  - atomic_send  : add SECCOMP_ADDFD_FLAG_SEND so injection and wake-up
//                   happen in a single ioctl and the tracee returns the new fd.
struct AddfdRequest {
    int srcfd = -1;
    int target_fd = -1;
    int newfd_flags = 0;
    bool atomic_send = false;
};

} // namespace seccomp_unotify
