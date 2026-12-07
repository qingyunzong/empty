# 分层树形 RCU 与四段回调队列

这是一个可嵌入的 C++17 内存回收库，提供：

- 多级、低扇出的 `rcu_node` 合并树，以及由 `gp_seq` 低两位状态编码驱动的宽限期状态机；
- 严格四段式 `rcu_segcblist`（`DONE` / `WAIT` / `NEXT_READY` / `NEXT`），每段携带目标 `gp_seq`，通过链表拼接完成加速、推进与批量弹出，不复制回调对象；
- 可嵌套的 `rcu_read_lock()` / `rcu_read_unlock()`、调度器读侧锁、上下文中静止态报告，以及阻塞式 `synchronize_rcu()`；
- 离线 CPU 排除、`dyntick-idle` 远程静止态检测与 `force_quiescent_state()`。

实现只依赖标准库、`<atomic>`、`<mutex>` / `<shared_mutex>` 与 `<condition_variable>`。

## 构建与测试

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Debug
cmake --build build -j
ctest --test-dir build --output-on-failure
```

严格告警已配置在库和测试目标上：`-Wall -Wextra -Wconversion -Werror`。

Sanitizer 构建：

```bash
# AddressSanitizer + UBSan
cmake -S . -B build-asan -DRCU_SANITIZE=ON
cmake --build build-asan -j
ASAN_OPTIONS=detect_leaks=0 ./build-asan/test_tree_rcu

# ThreadSanitizer
cmake -S . -B build-tsan -DRCU_TSAN=ON
cmake --build build-tsan -j
./build-tsan/test_tree_rcu
```

## 基本用法

```cpp
#include "tree_rcu/tree_rcu.hpp"

tree_rcu::Rcu rcu(16, 4, 4); // 16 个 CPU，叶子扇出 4，内部扇出 4
rcu.attach_thread(0);        // 把当前线程的逻辑 CPU 固定为 0

tree_rcu::rcu_head head;
rcu.call_rcu(&head, [](tree_rcu::rcu_head* h) {
    // 宽限期结束后才能到达这里
    (void)h;
});
rcu.synchronize_rcu();       // 阻塞到保护该回调的宽限期结束
```

读者侧：

```cpp
rcu.rcu_read_lock();
Object* p = shared.load(std::memory_order_acquire);
// 在临界区内使用 p；回调不会提前释放它
rcu.rcu_read_unlock();
```

写者侧应在发布“删除/替换”后再注册回调：

```cpp
Object* old = shared.exchange(fresh, std::memory_order_acq_rel);
if (old != nullptr) {
    rcu.call_rcu(&old->head, [](tree_rcu::rcu_head* h) {
        delete static_cast<Object*>(h);
    });
}
```

## 宽限期状态机

`gp_seq` 的低两位编码：

| 状态 | 值 | 含义 |
|---|---:|---|
| `idle` | 0 | 没有进行中的宽限期 |
| `wait_gps` | 1 | 已请求，正在初始化树掩码与回调绑定 |
| `done_gps` | 2 | 宽限期进行中，等待静止态 |
| `wait_fqs` | 3 | 宽限期进行中，等待强制静止态 |

每完成一轮宽限期，代际计数加一，因此一次完整周期消耗四个 `gp_seq` 值：

```text
start_gp():  gen*4 + 0  ->  gen*4 + 2
end_gp():    gen*4 + 2  ->  (gen+1)*4 + 0
```

`start_gp()` 在独占的 epoch 锁内自底向上初始化每个节点的 `qsmask`：叶子节点按在线 CPU 置位，内部节点按非空子节点置位；离线 CPU 不置位。随后把此前位于 `NEXT` 的回调绑定到本轮宽限期，最后才发布 `done_gps` 状态。回调如果在绑定窗口之外并发进入，会留在 `NEXT`，等待下一轮宽限期。

`report_qs(cpu)` 在 epoch 共享锁内重新检查该 CPU 的两个读侧嵌套计数（`read_nesting` 与 `sched_nesting`），清零叶子节点对应位。若叶子节点归零，则沿父链逐级清除对应子位，直到某层仍有其它子节点未完成，或根节点归零。根节点 `qsmask == 0` 时发布事件并唤醒 `synchronize_rcu()`。

`force_quiescent_state()` 对处于静止态的 CPU 远程报告：离线、`dyntick-idle` 或两个嵌套计数均为零的 CPU 都可以被代为报告；仍持有读侧临界区的 CPU 不会被清除。

## 四段回调队列

`rcu_segcblist` 的每段是侵入式单链表，`accelerate()`、`advance()` 与 `normalize_locked()` 只做 O(1) 拼接，不移动回调对象：

- `enqueue()`：追加到 `NEXT`，目标为 0（未绑定的惰性段）；
- `accelerate(target)`：把整个 `NEXT` 拼接到 `WAIT`（若 `WAIT` 为空）或 `NEXT_READY`，并记录目标 `gp_seq`；不会把回调改到更早的宽限期；
- `advance(completed)`：目标严格早于 `completed` 的 `WAIT` / `NEXT_READY` 段整体拼接到 `DONE`，随后把空的 `WAIT` 用 `NEXT_READY` 补齐；
- `extract_done_cbs()` / `extract_done()`：原子摘除整个 `DONE` 段并返回链头，调用方批量执行；`invoke_done_cbs()` 直接执行整个 `DONE` 段；
- `invoke_callbacks()`：按 CPU 摘除并逐个执行，先保存 `next` 再调用回调，允许回调释放自身。

同一 CPU 的回调按注册顺序执行；不同 CPU 之间不保证顺序。`synchronize_rcu()` 默认在宽限期结束后执行所有 `DONE` 回调（可通过 `rcu_config::drain_on_synchronize` 关闭）。`rcu_barrier()` 会以调用时刻的注册计数为快照，反复推进宽限期，直到快照中的回调全部执行完毕。

## 读侧嵌套与延迟抢占

- `rcu_read_lock()` / `rcu_read_unlock()` 支持任意嵌套：CPU 级 `read_nesting` 计数器只在最后一个 `rcu_read_unlock()` 时触发静止态报告。
- `rcu_read_lock_sched()` / `rcu_read_unlock_sched()` 是第二个独立的嵌套域，两个计数都归零才算静止态。
- `rcu_note_context_switch()` 在读侧区间外直接报告静止态；在区间内则把该事件计入 `deferred_qs`（延迟抢占计数），等嵌套归零后再报告。
- `synchronize_rcu()` 拒绝在读侧区间内调用，避免自死锁。

## 测试覆盖

`tests/test_tree_rcu.cpp` 包含：

- 四段队列的目标标记、两段同时先进、顺序与无拷贝抽取；
- 16 / 64 CPU 树形结构、叶子与内部节点级联清零、离线 CPU 排除、`dyntick-idle` 强制静止态；
- 嵌套读锁、调度器锁、延迟上下文切换与阻塞式 `synchronize_rcu()`；
- 8 个读者线程高频无锁读、2 个写者线程并发替换指针并用 `call_rcu` 回收的压测；
- 压测中每个对象维护活跃读者计数，回调执行时若仍有读者则记为违规；ASan/UBSan 同时验证真实释放没有 UAF；
- 结束时校验 `registered == invoked`、`callbacks_pending == 0`，确认 100% 回调执行、无泄漏。
