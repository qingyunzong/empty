高并发事件循环的核心机制 `epoll`（Linux `fs/eventpoll.c` 架构）在支持水平触发（LT）的同时，提供了边缘触发（`EPOLLET`）、单次触发（`EPOLLONESHOT`）与独占唤醒（`EPOLLEXCLUSIVE`）三种精细并发语义，并允许将一个 `epoll` 实例的文件描述符嵌套注册到另一个 `epoll` 实例中（要求严格防止有向环路及超过最大嵌套深度 5 层）；在 `epoll_wait` 扫描就绪链表（`rdllist`）期间，若有新的并发事件到达，内核通过将新事件暂存至溢出链表（`ovflist`）避免锁竞争与事件丢失，同时在边缘触发模式下仅当底层状态发生变化或新注册时才重新挂入就绪链，而在水平触发模式下扫描后若底层仍就绪须重新放回 `rdllist` 供下次 `wait` 立即返回。请为高并发异步网络运行时实现一套可嵌入的 C++17 `epoll` 事件多路复用状态机库（无外部依赖，`-Wall -Wextra -Wconversion -Werror`）。核心要求：1）实现 `epoll_ctl`（`ADD`、`MOD`、`DEL`）与多级嵌套 `epoll` 拓扑检查：执行 DFS/BFS 精确拦截直接/间接环路（返回 `ELOOP`）与嵌套深度超限（返回 `EINVAL`），且当被监控底层 fd 变为就绪时沿嵌套父链向上级联传播唤醒；2）严格区分 `LT`、`EPOLLET`、`EPOLLONESHOT`（触发一次后自动禁用该条目直至显式 `MOD` 重新武装）与 `EPOLLEXCLUSIVE`（同一 fd 被多个 `epoll` 监控时仅唤醒首个独占等待者避免惊群，且禁止嵌套或 `MOD` 更改）；3）实现 `rdllist` 与 `ovflist` 双链表扫描交接协议，确保 `epoll_wait` 在消费就绪事件的同时发生并发状态变更绝不丢失边缘触发通知（Zero Lost Wakeup）。测试须覆盖 LT/ET/ONESHOT/EXCLUSIVE 全部组合语义、5 层极限嵌套级联唤醒与成环拒收、以及并发收发交错压测零丢失唤醒。

## 库实现

- `include/epoll_state/epoll_state.hpp`：公开 C++17 API、与 Linux 兼容的事件位和错误码。
- `src/epoll_state.cpp`：线程安全的 `EpollNetwork` 状态机、侵入式 `rdllist`/`ovflist` 交接、触发策略、拓扑检查和嵌套级联。
- `tests/test_epoll_state.cpp`：语义矩阵、拓扑边界、确定性溢出交接、容量边界、16,000 条并发邮箱消息和 8,000 字节真实管道交错收发压测。

`EpollNetwork` 是共享拓扑注册表：普通整数表示底层来源/fd；`create_epoll()` 返回的句柄也可作为嵌套注册目标。`Epoll` 是持有 `EpollNetwork&` 的 RAII 包装。

```cpp
#include "epoll_state/epoll_state.hpp"

epollsm::EpollNetwork network;
const int epfd = network.create_epoll();
network.ctl(epfd, epollsm::EPOLLSM_CTL_ADD, 42,
            {epollsm::EPOLLSM_EPOLLIN | epollsm::EPOLLSM_EPOLLET, 0x1234});

network.notify(42, epollsm::EPOLLSM_EPOLLIN);
epollsm::Event events[64];
const int count = network.wait(epfd, events, 64, 1000);
```

`ctl()`、`notify()`、`set_ready()` 和 `close_epoll()` 返回 `EPOLLSM_OK` 或正的 errno 风格错误码（`EPOLLSM_EINVAL`、`EPOLLSM_ELOOP`、`EPOLLSM_EEXIST` 等）；`wait()` 返回事件数，失败时返回负的错误码，超时返回 `0`。

## 语义与拓扑

- LT 是默认模式：事件交付后，若来源当前仍匹配请求掩码，条目在扫描交接阶段重新进入 `rdllist`。
- ET 只在显式 `notify()` 状态到达或新 `ADD`/重新 `MOD` 武装时排队；扫描期间到达的新通知进入 `ovflist`，扫描结束后合入 `rdllist`。
- `EPOLLONESHOT` 成功交付后清除 `armed`；后续通知不会排队，直到 `EPOLL_CTL_MOD` 显式重新武装。它可与 `EPOLLET` 组合。
- `EPOLLEXCLUSIVE` 在同一来源的独占条目中按注册顺序选择第一个当前可用者；普通非独占条目仍按常规语义唤醒。独占注册到另一个 epoll 句柄返回 `EINVAL`；对独占条目执行 `MOD` 或在 `MOD` 中加入独占位返回 `EINVAL`；`EPOLLEXCLUSIVE | EPOLLONESHOT` 按 Linux 兼容边界拒绝。
- 嵌套深度按 epoll 到 epoll 的有向边计数，上限为 `EPOLLSM_MAX_NESTING_DEPTH = 5`。添加边前用 BFS 从目标回溯父节点以拦截直接/间接环并返回 `EPOLLSM_ELOOP`，再用 DFS 计算加入候选边后的最长链；超过 5 条嵌套边返回 `EPOLLSM_EINVAL`。
- 底层来源产生可交付条目后，实现会沿所属 epoll 的父链迭代传播 `EPOLLIN`，使五层嵌套链顶端在一次 `notify()` 后收到级联事件。

## 构建与测试

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
ctest --test-dir build --output-on-failure
```

两个目标均使用 `-std=c++17 -Wall -Wextra -Wconversion -Werror`。验证中还使用独立构建运行过 ThreadSanitizer 以及 AddressSanitizer + UndefinedBehaviorSanitizer，并将测试二进制连续重复运行 30–50 次；并发压测的消息/字节计数均与发送量一致，`ovflist` 合入计数大于零且无丢失。
