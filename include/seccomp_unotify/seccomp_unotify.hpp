#pragma once

// Seccomp unotify interception scheduling library (C++17, Linux 5.0+).
//
// Public surface:
//   status.hpp        - errno-style Status
//   types.hpp         - protocol constants, Notification, lifecycle state machine
//   transport.hpp    - IUnotifyTransport boundary (RECV/VALID/SEND/ADDFD)
//   coordinator.hpp  - thread-safe registry, monotonic ids, state machine,
//                       TOCTOU token validation and disconnect cleanup
//   linux_backend.hpp- real Linux ioctl transport
//   filter.hpp        - cBPF USER_NOTIF filter + NEW_LISTENER installer
//   supervisor.hpp    - multi-tracee concurrent receiver/worker scheduler
//
// Typical embedding:
//   int fd;
//   installUserNotifListener({__NR_openat, __NR_mkdir}, fd);
//   Supervisor supervisor(std::make_unique<RealUnotifyTransport>(fd));
//   supervisor.setHandler([&](HandlerContext& ctx) {
//       if (!ctx.validateAlive().ok()) return;          // TOCTOU re-check
//       int injected = -1;
//       ctx.injectFdAtomic(source_fd, target_fd, O_CLOEXEC, injected);
//   });
//   supervisor.start();
//   ... spawn/fork tracees whose syscalls hit the filter ...
//   supervisor.stop(); // wakes all pending tracees with ENOSYS and closes fd

#include "seccomp_unotify/coordinator.hpp"
#include "seccomp_unotify/filter.hpp"
#include "seccomp_unotify/linux_backend.hpp"
#include "seccomp_unotify/status.hpp"
#include "seccomp_unotify/supervisor.hpp"
#include "seccomp_unotify/transport.hpp"
#include "seccomp_unotify/types.hpp"
