# PS Recovery Kernel

可嵌入的 C++20 高并发有序键值恢复内核。它把无锁跳表、CRC 预写日志、序列号锚定增量保存点、快进日志对齐和断电残缺节点幂等清扫组合成一个无第三方依赖的静态库。

## 解决的问题

- 只重放单点 WAL 时，海量累积更新会让重启时间随历史操作数线性增长。
- 直接异步写内存快照可能在半途掉电后留下残缺快照、临时文件或新旧锚点不匹配。
- 多线程写入会产生序列号顺序与内存 CAS 完成顺序不一致的问题。

本实现的恢复路径只加载“最新完整保存点”，然后从该保存点锚定的 WAL 对齐位置重放增量段，因此恢复成本主要由最近一个保存点之后的增量决定。

## 核心机制

- `ps::LockFreeSkipList`：多级原子指针跳表；值使用原子 `shared_ptr<const SkipListValue>` 发布，更新按序列号保留最高版本，逻辑删除使用 tombstone。
- `ps::WalLog`：段化 append-only WAL；每帧包含小端头部、单调序列号、键、二进制值、头部 CRC 和载荷 CRC；每个段有文件头。
- `ps::SnapshotStore`：快照包含锚点序列号、WAL 段号、段内偏移、条目版本和全文件 CRC；先写 `snapshots/tmp/*.tmp`，fsync 后原子 rename 为 `snapshot-<seq>.snap`，再原子发布 `manifest`。
- 保存点屏障：检查点持有 `std::shared_mutex` 的独占屏障；所有写路径在共享屏障内完成 WAL 追加和跳表应用。获得独占屏障时，所有锚点之前的写入均已完成，随后复制一致条目并轮转 WAL 段。
- 快进对齐：保存点记录 `(anchor_sequence, wal_segment_id, wal_offset)`。恢复时优先定位锚点段偏移，再按段号顺序重放更新段；锚点段已被 GC 删除时，直接从更大的段号开始。
- 幂等清扫：启动时删除所有 `.tmp`、扫描并删除 CRC/结构无效的 `snapshot-*.snap`、截断 WAL 尾部不完整帧、重新发布 manifest，并删除已被快照覆盖的旧 WAL 段和旧快照。
- 崩溃注入测试缝：`ps::FaultHooks` 可模拟 WAL 半帧写入，以及快照临时文件完成、快照改名后、manifest 临时文件阶段的掉电异常。

## 目录结构

```text
include/ps/
  types.hpp             # Config、报告、错误和故障钩子
  crc32.hpp             # 软件 CRC32
  file_io.hpp           # RAII 文件、pread/pwrite 风格读取、fsync、目录 fsync
  wal.hpp               # 段化 WAL 和扫描摘要
  snapshot.hpp          # 快照/manifest 格式与选择修复
  skip_list.hpp         # 无锁并发跳表
  persistent_store.hpp  # 对外嵌入 API 和恢复编排
  ps_kernel.hpp         #  umbrella header
src/                    # 库实现
tests/                  # core、并发、掉电循环、恢复基准
examples/basic_example.cpp
scripts/validate.sh     # Release + CTest + 百万基准 + ThreadSanitizer
```

## 持久化布局

```text
<directory>/
  ps.lock
  wal/
    wal-00000000000000000001.log
    wal-00000000000000000002.log
  snapshots/
    manifest
    snapshot-00000000000000080000.snap
    tmp/
```

默认 `Config::wal_fsync = true` 且 `Config::artifact_fsync = true`，适合崩溃认证部署。基准为了测量恢复路径可关闭每写一次 fsync，但仍使用相同文件格式和恢复逻辑。

## 快速使用

```cpp
#include "ps/ps_kernel.hpp"

ps::Config config;
config.directory = "./ps-data";

auto store = ps::PersistentSkipList::open(config);
store->put(1001, "value");
store->erase(1002);
store->checkpoint();
store->close();

auto recovered = ps::PersistentSkipList::open(config);
auto value = recovered->get(1001);
```

`put` 和 `erase` 返回全局单调 WAL 序列号。`checkpoint()` 同步返回 `CheckpointReport`；`checkpoint_async()` 返回 `std::future<CheckpointReport>`。

## 构建与测试

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j"$(nproc)"
ctest --test-dir build --output-on-failure

./build/ps_basic_example ./example-data
./build/ps_recovery_benchmark
./build/ps_recovery_benchmark --delta
```

ThreadSanitizer：

```bash
cmake -S . -B build-tsan -DCMAKE_BUILD_TYPE=Debug -DPS_ENABLE_TSAN=ON
cmake --build build-tsan -j"$(nproc)"
TSAN_OPTIONS="halt_on_error=1:abort_on_error=1" \
  ctest --test-dir build-tsan --output-on-failure
```

压力和掉电循环可调：

```bash
PS_CONCURRENCY_THREADS=16 PS_CONCURRENCY_OPS=20000 \
  ./build/ps_concurrency_test

PS_POWER_CYCLES=100 PS_POWER_OPS=100 \
  ./build/ps_power_cycle_test

./scripts/validate.sh
```

测试程序遵循 `TMPDIR`；CTest 会把测试临时目录设置到构建树内的 `test-tmp`。

## 已执行验证

在当前 Linux + GCC 15.2 + CMake 4.2 容器中已验证：

- 默认 Release CTest：5/5 通过，覆盖核心等价性、12 线程并发、25 轮注入掉电、快速快照恢复和快速增量恢复。
- ThreadSanitizer CTest：5/5 通过；另以 `PS_CONCURRENCY_THREADS=16 PS_CONCURRENCY_OPS=8000` 运行 128,000 次并发变更，TSAN 无竞争报告且重启状态一致。
- ASan + UBSan CTest：5/5 通过，包含快速增量恢复（该沙箱内 LSan 与 ptrace 限制冲突，因此运行时设置 `ASAN_OPTIONS=detect_leaks=0`，性能基准通过 `PS_RECOVERY_LIMIT_MS=5000` 放宽消毒构建阈值）。
- `scripts/validate.sh` 已端到端跑通：Release 五件套、百万更新基准和 TSAN 五件套全部成功。
- 100 轮掉电循环：6,530 次成功变更、80 次注入崩溃，覆盖 WAL 半帧、快照临时文件、快照改名后、manifest 临时文件和干净检查点；每轮重启后逐键比对，最差恢复约 390 ms。
- 百万更新基准：200,000 键、1,000,000 次更新、11 个保存点；最新快照模式恢复约 135–250 ms。
- 增量快进基准：800,000 更新锚点后再写 200,000 条 WAL，恢复加载 200,000 个快照条目并重放 200,000 条增量（扫描约 21.6 MB），恢复约 537 ms，全部键值等价。

具体机器上的耗时会受磁盘和调度影响；自动化快速测试把优化构建的恢复阈值设为 1000 ms，TSAN 构建通过 `PS_RECOVERY_LIMIT_MS=5000` 放宽插桩开销。
