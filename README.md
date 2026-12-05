# gsb-three-tier-storage

可嵌入的 C++17 三级存储异步预取 / 换出调度库，面向单机或小集群微调百亿级参数模型时的
DeepSpeed ZeRO-Infinity / Offload 运行时存储管理层：

`Device（显存，字节硬预算） -> Pinned Host（锁页内存，固定槽位池） -> NVMe File（分片文件）`

库只依赖 C++17 标准库（`std::thread / mutex / condition_variable / fstream / filesystem` 等），
线程安全，编译选项为 `-std=c++17 -Wall -Wextra -Wconversion -Werror`，并附带 5 个 CTest 目标
（4 个测试二进制、共 12 个测试用例，以及一个流水线演示）。

> 说明：本仓库在无 CUDA / 无真实锁页内存的环境中把 Device 与 Pinned 两级建模为受预算控制的
> 字节缓冲与固定槽位；调度、状态机、记账、屏障与 I/O 并发逻辑与真实部署完全一致。落地到真机时，
> `ShardLease::data()` 返回的设备缓冲对应显存指针，槽位存储对应 `cudaHostAlloc` / `mlock` 页，
> NVMe 层替换为 `io_uring`/异步文件 IO 即可，调度层无需改动。

## 需求与验证对照

| 任务要求 | 实现机制 | 对应测试 |
| --- | --- | --- |
| 显式层级预算池，设备字节 / 锁页槽位硬上限，状态机 `ON_NVME→PREFETCHING→IN_PINNED→ON_DEVICE→EVICTING→ON_NVME` | `StorageConfig::device_budget_bytes` 与 `pinned_pool_slots`；每次迁移在锁内记账并执行 `invariant_report_locked()`，越界即抛 `logic_error`；`Stats::peak_*` 与采样线程记录峰值 | `test_budget_pipeline`（3 轮前反向 + 动态序列，峰值恰好 12288B / 4 槽）、`multithreaded_io_pool_stress...`（4 IO 线程、24 分片、自动槽容） |
| 前瞻窗口 `K` 预取 + 引用计次 Pin；共享权重 / 重计算再次命中在途或常驻，绝不重复 I/O | `lookahead(seq, i)` 发起 `seq[i+1..i+K]`；每分片单一 `IoJob` 去重；`ShardLease` 即 Pin，`pin_count>0` 的分片不参与驱逐；`read_io_count` 精确计数 | `inflight_prefetch_coalesces_single_io`（两次 prefetch 仅 1 次读）、`tied_embedding_reuse_across_sequence`（tied id 两次访问只读 1 次，嵌套 lease 共享同一设备指针） |
| 脏梯度异步回写 + RAW 写后读屏障，消除脏读 / 死锁 | 脏分片驱逐时 `ON_DEVICE→EVICTING`，经锁页槽异步写 NVMe；`acquire` 遇到 `EVICTING` 时按 `RawMode` 等待写回落盘后重读新文件（`WaitForDurable`），或对仍在队列中的写作业取消并从内存缓冲安全移交（`HandoffQueued`）；写失败把权威脏数据恢复回设备/锁页 | `raw_wait_for_durable_barrier_returns_fresh_data`（实测等待 152ms，读到 0xBB）、`raw_handoff_queued_write_from_memory_buffer`（0ms 移交、0 次写启动、随后落盘正确）、`raw_barrier_from_concurrent_caller_thread` |
| 异步故障 / 取消安全排空 | 可注入 `fault_inject`；读失败释放槽位回 `ON_NVME` 并有限重试；写失败恢复脏数据并由 `drain()/flush_dirty()` 上报；`cancel_pending_prefetches()` 取消排队读并回收槽位，暂停门控中的作业也能 settle；`shutdown()` 先排空再 join，幂等 | `prefetch_failure_reports_and_retries`、`dirty_write_failure_recovers_and_reflush_persists`、`cancel_queued_prefetches_releases_slots_and_keeps_working`、`cancel_prefetch_parked_at_pause_gate_settles_cleanly`、`shutdown_drains_jobs_and_is_idempotent` |
| 多轮前反向流水线重叠 | I/O 在后台 worker 执行，测试在模拟计算区间 sleep；`JobTrace` 记录每个 I/O 的起止时刻，与计算区间求交验证重叠；逐字节校验多轮 marker 连贯性并直接核对 NVMe 文件 | `budget_multi_round_forward_backward_pipeline_overlap`（48 个层步、30 个 I/O 作业与计算重叠、其中 23 个写回重叠） |

## 目录结构

```
include/gsb/storage_manager.hpp   公共 API（配置 / 状态 / 快照 / Lease / StorageManager）
src/storage_manager.cpp          全部实现：状态机、预算池、调度器、IO worker、RAW、取消
tests/gsb_test.hpp               零依赖微型测试框架（GSB_TEST / REQUIRE / ctest 友好）
tests/test_helpers.hpp           marker / 缓冲校验 / 时间区间 / 临时目录辅助
tests/test_budget_pipeline.cpp   预算 + 多轮前反向重叠 + 多 IO 线程压力
tests/test_dedup_pin.cpp         在途去重 / tied embedding 复用 / Pin 引用计数
tests/test_raw_barrier.cpp       RAW 等待屏障 / 排队移交 / 并发调用方
tests/test_failure_cancel.cpp    故障注入恢复 / 取消排空 / 暂停门控 / 关闭
examples/pipeline_demo.cpp       可运行的最小流水线演示
CMakeLists.txt                   静态库 gsb_storage + 4 测试 + demo + ctest + install
```

## 构建与测试

```bash
cmake -S . -B build
cmake --build build -j
ctest --test-dir build --output-on-failure
```

直接运行单个测试二进制也可以：

```bash
./build/test_budget_pipeline
./build/test_dedup_pin
./build/test_raw_barrier
./build/test_failure_cancel
./build/pipeline_demo
```

所有库与测试目标都强制 `-Wall -Wextra -Wconversion -Werror`（g++ 15 验证通过）。
测试临时目录优先使用环境变量 `TMPDIR` 下的专属目录，结束自动清理（设置 `GSB_KEEP_TMP=1` 可保留）。

额外的并发/内存校验（已在本仓库验证）：

```bash
cmake -S . -B build-tsan -DCMAKE_BUILD_TYPE=Debug \
  -DCMAKE_CXX_FLAGS="-fsanitize=thread -fno-omit-frame-pointer -g -O1"
cmake --build build-tsan -j && ctest --test-dir build-tsan

cmake -S . -B build-san -DCMAKE_BUILD_TYPE=Debug \
  -DCMAKE_CXX_FLAGS="-fsanitize=address,undefined -fno-omit-frame-pointer -g -O1"
cmake --build build-san -j
# 沙箱内 LeakSanitizer 受 ptrace 限制时：
ASAN_OPTIONS=detect_leaks=0 ctest --test-dir build-san
```

结果：Release 下 `ctest` 连续 8+ 次全部通过；TSan 0 告警；ASan+UBSan 0 报告。

## 快速开始

```cpp
#include "gsb/storage_manager.hpp"
using namespace gsb::storage;

StorageConfig cfg;
cfg.nvme_dir            = "/var/run/gsb_nvme";   // 每个 shard 一个 <id>.bin
cfg.device_budget_bytes = 4ull << 30;           // 设备层硬预算
cfg.pinned_pool_slots   = 16;                   // 锁页槽位硬上限
cfg.pinned_slot_bytes   = 64ull << 20;          // 0 => 按最大分片自动 sizing
cfg.lookahead_k         = 2;                    // 前瞻窗口 K
cfg.io_read_delay       = std::chrono::microseconds(0);
cfg.raw_mode            = RawMode::WaitForDurable;

StorageManager store(cfg);
store.register_shard_with_fill(/*id=*/0, /*bytes=*/64ull << 20, /*fill=*/0);

// 训练循环（逐层）：
std::vector<uint64_t> seq = {0, 1, 2, 3};       // 静态或动态序列均可
for (std::size_t i = 0; i < seq.size(); ++i) {
  store.lookahead(seq, i);                       // 异步预取 i+1..i+K（自动去重）
  ShardLease w = store.acquire(seq[i]);          // Pin + 上设备；等待在途/RAW 屏障
  compute(w.data(), w.size());                   // 前向/反向计算（模拟或真实 kernel）
  update_gradients(w.data(), w.size());
  w.mark_dirty();                                // 标记脏 => 驱逐前必写 NVMe
  // w 析构 / release() 解除 Pin；压力驱动或 store.evict(id) / flush_dirty() 换出
}
store.flush_dirty();                             // 等待所有写回落盘
```

## API 概览

- 配置与观测：`StorageConfig`、`Stats`（I/O 计数、去重、RAW 等待/移交、驱逐、峰值预算）、
  `Snapshot` + `ShardInfo`（每分片状态 / Pin 计数 / 槽位 / 脏位 / 每分片 I/O 次数）、
  `job_traces()`（I/O 起止时间线，用于重叠分析）、`check_invariants()`。
- 生命周期：`register_shard` / `seed_shard` / `register_shard_with_fill`、`shutdown()`。
- 调度：`prefetch(id)`、`lookahead(sequence, index)`、`acquire(id) -> ShardLease`、
  `evict(id)`、`flush_dirty()`、`drain()`、`cancel_pending_prefetches()`。
- 确定性测试钩子：`pause_io()/resume_io()`（worker 完成当前作业后不再启动新作业）、
  `StorageConfig::fault_inject`、`StorageConfig::on_io_start`（可阻塞的调度门）。
- 错误模型：所有控制面返回 `Status`（`Ok/NotFound/Busy/BudgetExhausted/IoError/
  Cancelled/Shutdown/...`）；后台作业失败进入 `take_background_errors()`，
  `drain()/flush_dirty()` 聚合返回 `IoError`；前台 `acquire` 对持续读故障在有限重试后返回
  无效 `ShardLease`（`lease.status()`），不泄漏槽位 / Pin。

## 并发与一致性要点

- 单一管理锁保护状态机、预算记账与作业队列；文件 I/O、注入延迟与测试钩子在锁外的 worker 执行，
  因此 I/O 与调用方计算天然重叠；完成回调重新加锁迁移状态并 `notify_all`。
- 每个分片同一时刻至多一个活动 I/O 作业；预取去重以 `ShardState + Shard::io` 为准，
  队列中重复请求直接计入 `dedup_reuses`。
- 预算迁移顺序保证“先释放旧层级记账、再占用新层级”，且所有迁移后执行不变量校验；
  槽位不足时回收干净的 `IN_PINNED`（LRU、非 Pin、非脏）副本，仍不足则在条件变量上等待
  I/O 完成释放，不会在持锁状态下做 I/O。
- RAW 协议：脏写回期间分片处于 `EVICTING` 且权威字节位于槽位缓冲；新 `acquire` 要么等待
  写完成后从刚落盘的文件重载（`WaitForDurable`），要么在写作业仍处于队列时删除该作业并把
  槽位缓冲所有权直接移交给设备 lease（`HandoffQueued`，通过共享 `shared_ptr` 断别名 +
  队列删除持锁保证无并发访问）。写失败时脏数据恢复到设备（预算允许）或保留在脏锁页槽中，
  后续 `flush_dirty` 重试，绝不把陈旧 NVMe 当作最新数据。
- 取消只针对推测性的排队读预取（写回是持久化关键路径，不取消；关闭时统一排空）；
  被取消作业的槽位与状态由终止路径统一回收，`active_jobs` 计数与队列严格配平。
