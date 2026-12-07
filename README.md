# Seccomp unotify 拦截调度 / TOCTOU 校验 / 原子 FD 注入状态机库

可嵌入的 C++17 库，面向 Linux 5.0+ 的 `SECCOMP_RET_USER_NOTIF` /
`seccomp_unotify` 机制（容器安全运行时的 Supervisor 侧）。库本身只依赖
C++17 标准库与 Linux UAPI（仅后端/过滤器翻译单元包含 `<linux/seccomp.h>`），
并用 `-Wall -Wextra -Wconversion -Werror` 作为所有目标的强制编译门槛。

## 能力与需求映射

- **多 Tracee 并发拦截队列 + 完整生命周期状态机**：`INIT -> SENT ->
  REPLIED / DEAD`；库内 `MonotonicIdAllocator` 精确分配全局唯一单调 64 位
  `id`（多线程 `fetch_add`，单测校验 8 线程 × 2000 无重复、有序）；每条通知
  同时携带内核令牌 `kernel_id`（`seccomp_notif.id`，用于四类 ioctl）。
- **四类控制操作**：`RECV`（`Coordinator::recv`）、`ID_VALID`
  （`Coordinator::validate`）、`SEND`（`Coordinator::reply`）、`ADDFD`
  （`Coordinator::addfd` / `injectFd`）。
  - 重复应答、对未知/已 `REPLIED`/`DEAD` 记录操作 → `ENOENT`（与内核令牌
    失效语义一致）。
  - `SECCOMP_USER_NOTIF_FLAG_CONTINUE` 与非零 `error` 冲突、errno 越界、
    未知标志、非法 ADDFD 参数 → 本地直接 `EINVAL`，不触发系统调用。
  - 仅 `SENT` 态接受控制操作；非法状态迁移由纯函数边表
    `canTransition/advanceState` 统一裁决。
- **原子 FD 注入**：`AddfdRequest` 精确构造
  `SECCOMP_IOCTL_NOTIF_ADDFD` 请求；`target_fd >= 0` 置
  `SECCOMP_ADDFD_FLAG_SETFD`，`atomic_send` 置
  `SECCOMP_ADDFD_FLAG_SEND`，单次 ioctl 完成“注入 + 唤醒 Tracee 返回新 FD”。
  Tracee 此时已 `SIGKILL` 时内核返回 `ENOENT`，记录迁移 `DEAD`，不提交注入。
- **多线程 TOCTOU 防护**：注册表与每条记录的 `operation_mutex` 保证
  “ID_VALID → 敏感读/注入 → SEND”序列对同一通知串行化；Handler 上下文提供
  `validateAlive()`，要求在敏感内存读取/FD 注入前后反复校验令牌。
- **断连清理**：`Supervisor::stop()` / `Coordinator::shutdown(ENOSYS)` 对所有
  仍 `SENT` 的通知逐个 `SEND error=ENOSYS` 后关闭监听句柄；
  `Coordinator::closeListenerRelease()` 直接关闭句柄，由内核在最后一个引用
  释放时唤醒全部挂起 Tracee 并返回 `-ENOSYS`（Supervisor 异常退出被
  `SIGKILL` 时的内核兜底路径），杜绝永久卡死。

## 目录结构

```
include/seccomp_unotify/
  status.hpp          # errno 风格 Status
  types.hpp           # 协议常量、Notification/决策结构、生命周期状态机边表
  transport.hpp        # IUnotifyTransport 边界（RECV/VALID/SEND/ADDFD）
  coordinator.hpp     # 单调 ID、线程安全注册表、状态机、TOCTOU、断连清理
  linux_backend.hpp   # RealUnotifyTransport（真实 ioctl 后端）
  filter.hpp          # cBPF USER_NOTIF 过滤器 + NEW_LISTENER 安装器
  supervisor.hpp     # 接收线程 + 工作线程池调度器与 HandlerContext
  seccomp_unotify.hpp # 伞头文件
src/                  # 上述声明的实现（静态库 seccomp_unotify）
examples/supervisor_demo.cpp
tests/
  test_framework.hpp   # 零依赖微型测试框架
  test_util.hpp/.cpp   # 临时目录/管道/超时回收/子进程工具
  fake_transport.hpp   # 内存 unotify 模拟器（脚本化令牌死亡与协议录制）
  test_state_machine.cpp   # 纯状态机/规则/并发/Fake 测试（9 例）
  test_kernel_kill.cpp     # 真实内核：审查中途 SIGKILL -> ID_VALID ENOENT
  test_kernel_addfd.cpp   # 真实内核：12 Tracee / 4 worker 原子 ADDFD+SEND
  test_kernel_shutdown.cpp# 真实内核：关闭监听句柄 -> 全部 Tracee 收 ENOSYS
  test_kernel_abort.cpp    # 真实内核：Supervisor 被 SIGKILL -> 零挂起唤醒
```

## 构建与测试

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
ctest --test-dir build --output-on-failure
```

五个 CTest 用例：

| CTest | 覆盖的需求场景 | 验证要点 |
| --- | --- | --- |
| `su_test_state_machine` | 状态机/规则/ID/TOCTOU/并发 | 9 个用例、275 项断言；Fake 传输精确录制 ioctl 协议字 |
| `su_test_kernel_kill` | Tracee 审查中途被 `SIGKILL` | 24 项断言；`waitpid` 确认 SIGKILL；轮询 `ID_VALID` 得 `ENOENT`；状态 `DEAD`；后续 SEND/ADDFD 均 `ENOENT`；目录未创建 |
| `su_test_kernel_addfd` | 并发多 Tracee 原子 `ADDFD+SEND` | 273 项断言；12 个 Tracee、4 worker；观测到 4/4 并发；每个 Tracee 的 `openat` 返回指定 FD（300+i）并读到注入文件内容 |
| `su_test_kernel_shutdown` | 关闭监听句柄断连清理 | 91 项断言；5 个挂起 Tracee 在 `closeListenerRelease()` 后全部 `mkdir -> -1/errno=ENOSYS`；记录迁移 `DEAD` |
| `su_test_kernel_abort` | Supervisor 异常退出零挂起 | 56 项断言；独立 Supervisor 子进程 RECV 后被 `SIGKILL`；测试进程设 subreaper 回收孙 Tracee；4 个 Tracee 全部经内核释放路径收到 `ENOSYS` 并退出 |

内核用例在 `SECCOMP_RET_USER_NOTIF` 不可用时打印 `SKIP` 并返回 0；当前验证环境
（Linux 6.6 WSL2、g++ 15.2、CMake 4.2）全部真实执行并通过，连续 10 轮 ctest
无 flake；核心并发测试另经 ThreadSanitizer 与 AddressSanitizer+UBSan 验证
（ASan 构建中 LeakSanitizer 因沙箱 ptrace 限制关闭）。

## 快速嵌入

```cpp
#include "seccomp_unotify/seccomp_unotify.hpp"
using namespace seccomp_unotify;

int listener_fd = -1;
installUserNotifListener({__NR_openat, __NR_mkdir}, listener_fd);

Supervisor supervisor(std::make_unique<RealUnotifyTransport>(listener_fd),
                      SupervisorConfig{/*worker_threads=*/4});
supervisor.setHandler([&](HandlerContext& ctx) {
    if (!ctx.validateAlive().ok()) return;        // TOCTOU 复查

    int remote_fd = -1;
    // 原子 ADDFD(SETFD|SEND)：把 source_fd 注入 Tracee 的 target_fd，
    // 并让被拦截的 openat 直接返回 target_fd。
    ctx.injectFdAtomic(source_fd, /*target_fd=*/300, O_CLOEXEC, remote_fd);

    // 或：ctx.reply(0, 0); / ctx.replyError(EPERM); / ctx.continueSyscall();
});
supervisor.start();
// ... fork/启动受监控 Tracee，其过滤器在 fork 后继承 ...
supervisor.stop();   // 仍挂起的通知以 ENOSYS 唤醒并关闭监听句柄
```

更完整的可运行示例见 `examples/supervisor_demo.cpp`（构建目标
`su_example_supervisor`）。

## 设计说明

- **传输边界可替换**：`Coordinator` 只依赖 `IUnotifyTransport`，状态机规则可在
  无内核环境下用 `FakeTransport` 做确定性测试；生产后端
  `RealUnotifyTransport` 是薄 ioctl 封装。
- **线程模型**：一个 receiver 线程用 `poll`（带超时，保证 stop 及时）驱动
  `RECV` 入队；N 个 worker 线程从线程安全队列取通知并执行用户 Handler；
  注册表用 `registry_mutex_` 保护 map，每条记录另有 `operation_mutex`
  串行化同一通知的 VALID/SEND/ADDFD 序列。
- **ID 语义**：`Notification::id` 是库内全局单调句柄（调度、队列、测试断言
  使用）；`Notification::kernel_id` 是内核令牌，所有 ioctl 均使用它，因此库不
  假设内核 ID 从 1 开始（实测内核为随机基址上的单调 64 位计数器）。
- **断连双保险**：优雅路径 `shutdown()` 显式回 `ENOSYS` 后 close；异常死亡
  路径由内核在监听 fd 最后引用关闭时释放全部等待者（实测对 Tracee 呈现
  `-ENOSYS`），`test_kernel_abort` 以真实 `SIGKILL` 验证零挂起。
- **编译标准**：库与全部测试/示例均以 C++17（`CMAKE_CXX_EXTENSIONS OFF`）和
  `-Wall -Wextra -Wconversion -Werror` 编译；公共核心头文件不依赖 Linux 头。
