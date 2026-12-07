# gsb-cp · C++17 `Reflector` + `DeltaFIFO` 核心引擎

面向云原生声明式控制面编排器的零第三方依赖 C++17 核心库。围绕**确定性对象键**与**单调
`resourceVersion` 版本序**，实现长连接 `List + Watch` 调谐管道中的三项关键机制：

1. **`Reflector` 版本守卫与断流重建**：消费全量 `List` 快照与 `Added/Modified/Deleted/Bookmark`
   增量事件，按数值化单调 `resourceVersion` 拦截乱序回退；遭遇 `410 Gone` 压缩断层时执行
   单次加锁的原子 `Replace` 重同步，与本地缓存 diff，为断线期间消失的对象合成
   `DeletedFinalStateUnknown` 墓碑（`Delta.finalStateUnknown = true`），保证终结器清理不漏对象。
2. **`DeltaFIFO` 按键增量合并队列**：跨键保持 FIFO 消费序，单键维护有序变更切片；规范压缩
   连续重复 `Deleted`（保留最新状态）；`Pop` 回调失败时把已批处理切片重插队首，并合并回调
   执行期间并发抵达的全部新增增量（旧批在前、新增量在后），不丢任何变更。
3. **非侵入式周期 `Resync`**：仅对“本地缓存存在且当前无待处理增量切片”的键注入 `Sync`，
   已在 `DeltaFIFO` 排队的实时更新键被跳过；重复 tick 不会累积重复 `Sync`。

仅依赖 C++17 标准库与 pthread（CMake `Threads`），无任何第三方库、无网络、无代码生成。

## 目录结构

```
include/gsb/cp/
  key.hpp          # ObjectKey：确定性 "ns/name" 键与序
  version.hpp      # resourceVersion 数值/字典比较 + VersionGuard 高水位守卫
  object.hpp       # Object / WatchEvent / WatchError(410) / Delta / ProcessResult
  stop_token.hpp   # 线程协作取消令牌
  store.hpp        # IKeyLister 接口 + 线程安全 ObjectCache 本地缓存
  delta_fifo.hpp   # DeltaFIFO：按键合并队列、Delete 压缩、Pop 重试、Replace、Resync
  reflector.hpp    # ListerWatcher/WatchSource 抽象 + Reflector 管道与 run 循环
  resync_loop.hpp  # ResyncLoop：周期驱动 DeltaFIFO::resync()
  gsb_cp.hpp       # Umbrella header
src/               # 对应实现，编译为静态库 gsb_cp（别名 gsb::cp）
tests/             # 自研极简确定性测试框架 + 15 个测试用例（209 条断言）
examples/quickstart.cpp  # 可运行的最小嵌入接线示例
```

## 构建与测试

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
ctest --test-dir build --output-on-failure
./build/gsb_tests          # 直接运行确定性测试集
./build/gsb_quickstart      # 最小端到端示例（脚本化 ListerWatcher）
```

测试不依赖 gtest/catch（环境中也没有），`tests/test_harness.hpp` 是自带的注册表式断言框架；
`tests/fakes.hpp` 提供可脚本编排的 `ScriptedListerWatcher` / `ScriptedWatchSource` 与并发闸门
`Gate`，所有场景均可重复、确定性地复现。

可选的并发/内存校验（已在本环境验证）：

```bash
cmake -S . -B "$TMPDIR/tsan" -DCMAKE_CXX_FLAGS="-fsanitize=thread -g -O1" \
  -DCMAKE_EXE_LINKER_FLAGS="-fsanitize=thread"
cmake --build "$TMPDIR/tsan" --target gsb_tests -j
"$TMPDIR/tsan/gsb_tests"
```

## 核心 API 与接线

```cpp
using namespace gsb::cp;

ObjectCache cache;                         // 本地缓存（同时作为 FIFO 的 knownObjects）
DeltaFIFO fifo(defaultKeyFunc, &cache);    // 按键合并队列
Reflector reflector(listerWatcher, fifo);  // ListerWatcher 由编排器对接真实 API

reflector.bootstrap();                     // 全量 List -> 原子 Replace（Sync + 墓碑）
reflector.ingest(watchEvent);              // 单事件：版本守卫 -> FIFO
reflector.rebuildAfterGone(watchError);    // 410：重新 List + Replace 对账

ResyncLoop resync(fifo, std::chrono::minutes(1)); // 周期 Sync 去重注入
resync.start();

// 消费线程：Pop 回调把增量应用到缓存 / 驱动调谐；失败返回 failure 即自动重试
StopToken stop;
fifo.pop([&](const Deltas& batch) -> ProcessResult {
    for (const Delta& d : batch) {
        cache.applyDelta(d);
        if (d.isTombstone()) {
            finalizerCleanup(d.object.key, d.object); // DeletedFinalStateUnknown
        }
        reconcile(d.object);
    }
    return ProcessResult::success();
}, &stop);
```

生产环境只需实现 `ListerWatcher::list()` 与 `ListerWatcher::watch(rv)`（对接你的 List/Watch
HTTP 客户端，把 410 映射为 `WatchError{410, ...}`）；测试与示例使用脚本化 fake。

## 语义约定

- **版本序**：`resourceVersion` 为纯十进制时按数值比较（`"10" > "9"`），否则回退字典序；
  `VersionGuard` 以每次 List 的 RV 为权威基线，Watch 事件 RV 严格小于高水位即计为
  `stale_rejected` 且不入队；相等 RV 视为重复投递放行；`Bookmark` 仅推进检查点、不产生 Delta。
- **原子 Replace**：`DeltaFIFO::replace` 在同一把互斥锁内完成全部 `Sync` 入队与缓存 diff
  墓碑合成，期间 `push/pop/resync` 均不可插入，保证快照切换的原子性。
- **墓碑合成**：缓存键集合与新快照键集合做差；缺失键用缓存中最后已知对象构造
  `Delta{Deleted, lastKnown, finalStateUnknown=true}`，经同一按键队列顺序消费。
- **Delete 压缩**：仅压缩同一键切片内**连续**的 `Deleted` 段，保留段内最后（最新修订）记录；
  重试合并处同样执行压缩。`Added/Updated/Sync` 之间以及与 Delete 之间的顺序全部保留。
- **Pop 重试**：弹出时把键与其切片整体移出（键进入 in-flight），回调在锁外执行；回调期间的
  并发 `push` 会为该键建立新切片并把键追加到队尾。回调失败时，合并切片 =
  `已处理批 + 期间新增切片`（再压缩），清除队列中该键的既有位置后重插**队首**；成功时期间
  到达的新增切片自然留在 `items_`/队列中等待下一次 Pop。
- **Resync 去重**：待处理判定为 `items_` 中存在该键切片（覆盖队列中与重试中的键）；
  `ObjectCache`/自定义 `IKeyLister` 中存在但无切片的键才注入一个 `Sync`。

## 确定性测试覆盖（`tests/`）

| 测试用例 | 覆盖机制 |
| --- | --- |
| `gone_410_replace_synthesizes_deleted_final_state_unknown` | 410 后 Relist 对账、C 键墓碑内容（rv/payload）、终结器清理恰好一次、队列顺序 |
| `reflector_run_loop_recovers_from_410_end_to_end` | `run()` 双 epoch、410 计数、二次 List/Watch、端到端墓碑 |
| `reflector_rejects_stale_rollback_events` | 版本回退拒绝、数值跨位（9→10→100）、Bookmark 推进、陈旧事件不入队 |
| `resource_version_compare_is_numeric_and_deterministic` | RV 比较器与守卫边界 |
| `pop_failure_requeues_batch_and_preserves_concurrent_increments` | 失败重插 + 回调内并发增量合并顺序保真（确定性重入） |
| `pop_retry_with_real_thread_concurrent_arrival_is_faithful` | 真实线程 + 闸门交织下的重试保真（TSan 干净） |
| `successful_pop_preserves_increments_arriving_during_callback` | 成功路径下回调期间并发增量不丢失 |
| `pop_callback_exception_is_treated_as_retryable_failure` / `blocking_pop_returns_stopped...` | 异常重试、停止/关闭契约 |
| `fifo_preserves_cross_key_fifo_and_per_key_slice_order` | 跨键 FIFO + 单键有序切片 |
| `fifo_compresses_consecutive_deleted_keeping_latest_state` | 连续 Deleted 压缩保留最新状态（含重试边界） |
| `resync_injects_sync_only_for_cached_keys_without_pending_deltas` | Resync 去重核心语义、重复 tick 不累积、排空后再注入 |
| `resync_ignores_keys_absent_from_cache_and_without_lister` | 缓存外键 / 无 knownObjects 的空操作 |
| `resync_loop_periodic_ticks_never_duplicate_pending_syncs` | 周期驱动在多 tick 下的去重不变量 |

## 线程模型

- `DeltaFIFO` 与 `ObjectCache` 各自内部加锁，可被 Watch 泵线程、消费线程、Resync 线程并发访问。
- `Reflector` 的泵循环与统计字段设计为单驱动线程使用；`ResyncLoop` 是可选的后台节拍线程，
  `StopToken` + `DeltaFIFO::close()` 用于优雅停机（`ResyncLoop` 析构自动 join）。

该库的概念划分与 `client-go` 的 `Reflector / DeltaFIFO / KnownObjects(Indexer) / DeletedFinalStateUnknown`
一一对应，但以现代 C++17 值语义与显式锁契约重写，便于直接嵌入任意 C++ 控制面进程。
