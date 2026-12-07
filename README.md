# cmwq —— 可嵌入的 C++17 并发受控工作队列

本项目把 Linux 内核的 **Concurrency Managed Workqueue (CMWQ)** 机制移植为一套
纯标准库、头文件即可嵌入的 C++17 库。多个逻辑工作队列共享同一组 worker 线程，
池依据 `nr_running` 动态弹性扩缩容，并提供颜色代际屏障刷新与同步取消。

## 内核语义到本库的映射

| 内核概念 | 本库实现 |
| --- | --- |
| `worker_pool`（每 CPU 共享池） | `cmwq::worker_pool`，内含 worker 线程、共享调度链表与 `nr_running` |
| `workqueue_struct` | `cmwq::workqueue_struct`，逻辑队列，持有一个 `pool_workqueue` |
| `pool_workqueue (pwq)` | `cmwq::pool_workqueue`，`max_active` / `delayed_works` / 颜色记账 |
| `work_struct` + `WORK_STRUCT_PENDING` | `cmwq::work_struct` 及其 `state` 状态机 |
| `nr_running` 与 manager 唤醒/建线程 | `block_begin()` / `block_end()` 钩子 + `wake_or_spawn_locked()` |
| 空闲 worker 缩容 | `idle_timeout` 超时后超出 `min_idle` 的 worker 自动退出 |
| flush 颜色屏障（`work_color`/`flush_color`/`nr_in_flight`） | pwq 的 `work_color` / `flush_color` / `inflight` |

## 核心机制

- **共享池与 `max_active` 限流**：多个 `workqueue_struct` 可绑定同一个
  `worker_pool`。每个逻辑队列的在途项超过 `max_active` 后进入 `delayed_works`，
  待活跃项完成后按序激活。
- **PENDING 幂等去重**：同一 `work_struct` 尚未开始执行时重复 `queue_work`
  返回 `false`；进入执行后允许重新入队一次（`RUNNING_REQUEUED`），但同一 work
  在池内绝不会并行重入执行。
- **每队列严格 FIFO**：入队时分配单调序号（`seq`），worker 仅派发满足
  `pwq.next_seq` 的队首项；取消产生的“空票”由 `advance_seq_locked` 自动跳过。
  因此 `max_active=1` 的队列严格串行，单 worker 池还保证严格 FIFO 完成序。
- **阻塞感知弹性调度**：工作项进入 sleep / I/O 等待时调用
  `pool.block_begin()`（或用 RAII 的 `io_wait_guard`）递减 `nr_running`；当
  `nr_running == 0` 且仍有可运行项时，立即唤醒空闲 worker，没有则动态创建，
  从而避免同核活锁。`block_end()` 恢复计数，维持受控并发。
- **空闲缩容**：超过 `min_idle` 的空闲 worker 在 `idle_timeout` 后退出，池自动
  回缩；下次负载到来时再按需增长。
- **多色代际屏障**：`flush_workqueue()` 捕获当前 `work_color` 作为屏障目标，
  之后新提交的任务使用更新的颜色，不会延长屏障。多个线程可并发 flush，且持续
  不断的新提交无法饿死任何一次 flush。
- **同步取消**：`cancel_work_sync()` 移除排队/延迟项，或等待正在执行的项彻底
  退出（含取消其执行期间发起的重入）。

## 快速上手

```cpp
#include <cmwq/cmwq.h>

cmwq::worker_pool pool(/*max_workers=*/32, /*min_idle=*/1,
                       /*idle_timeout=*/std::chrono::milliseconds(2000));
cmwq::workqueue_struct wq(pool, /*max_active=*/4);

cmwq::work_struct work([] { /* 任务体 */ });
wq.queue_work(work);   // 重复调用且未执行时返回 false
wq.flush_workqueue();  // 等待屏障之前的所有任务完成
wq.cancel_work_sync(work);
```

在任务内部模拟阻塞以触发弹性调度：

```cpp
cmwq::work_struct io_work([&] {
  cmwq::worker_pool::io_wait_guard guard(pool);  // 等价 block_begin/end
  do_blocking_io();
});
```

## 构建与测试

```bash
cmake -S . -B build
cmake --build build -j
ctest --test-dir build --output-on-failure
```

测试以 `-Wall -Wextra -Wconversion -Wsign-conversion -pedantic -Werror`
严格编译，覆盖：

1. `max_active=1` 串行保证（共享池）与单 worker 池严格 FIFO；
2. 阻塞任务经 `nr_running` 钩子唤醒备援 worker，防止活锁；
3. PENDING 幂等去重与同一 work 防并行重入；
4. 高并发生产者叠加多线程 `flush_workqueue` 的颜色屏障精确完成（不被饿死）；
5. `cancel_work_sync` 对排队、延迟、运行中及自重入项的同步取消；
6. 空闲超时自动缩容后仍可再次弹性扩容。

## 线程安全

所有共享状态由 `worker_pool` 内部互斥量保护；worker 调度与外部完成等待
（flush/cancel）使用独立条件变量。库本身仅依赖 C++17 标准库与 pthread。
