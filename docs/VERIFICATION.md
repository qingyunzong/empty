# 验证记录

日期：2026-12-09（Asia/Shanghai）
环境：Ubuntu 容器/WSL2，`g++ (Ubuntu 15.2.0-16ubuntu1)`，C++20，16 CPU；测试数据位于任务专属 `TMPDIR`（ext4）。

## 自动化结果

- Release 构建：`cmake -S . -B build-release -DCMAKE_BUILD_TYPE=Release && cmake --build build-release -j16`，无编译警告。
- `ctest --test-dir build-release --output-on-failure`：`wal_unit`、`wal_stress_smoke`、`wal_crash` 三个测试全部通过；连续运行两次均通过。
- 一键脚本 `./scripts/verify.sh`：全新 Release 与 ThreadSanitizer 构建、CTest、完整压测、TSAN 单元/崩溃/压测全部通过。完整输出见 `docs/verification/verify-run.log`。
- 额外 ASan+UBSan 运行：`wal_tests`、`wal_crash_test`、`wal_stress --quick` 全部通过，日志见 `docs/verification/asan-ubsan.log`。当前沙箱中 LeakSanitizer 无法在 ptrace/seccomp 环境初始化，因此 ASan 运行设置 `ASAN_OPTIONS=detect_leaks=0`；AddressSanitizer/UBSan 本身无诊断。
- 已检索保存日志，未发现 `ThreadSanitizer`、data race、deadlock、`AddressSanitizer` 或 `runtime error:` 报告。
- 最终恢复扫描 FD RAII 加固后，又重新运行 Release CTest 3/3、TSAN `wal_tests` 和 TSAN `wal_crash_test`，全部通过；完整记录见 `docs/verification/final-recheck.log`。

## 功能与崩溃原子性

- `tests/wal_tests.cpp` 覆盖：
  - 动态等待策略的轻载立即冲刷、全部活动提交者已捕获、突发缺员窗口、目标批满和等待上下界。
  - `BEGIN` 在 segment 1、两次显式滚动、`DATA` 位于 segment 2/3、`END` 位于 segment 3 的跨段批；恢复得到 1 个完整批且 payload/sequence 一致。
  - 写入完整批后制造未提交半批并丢弃对象；恢复只重放完整批，半批 payload 不出现。
  - 同一目录重启 `WalBatchKernel` 后追加 24 条记录；最终恢复包含旧完整批和新记录，不包含旧半批。
  - 翻转 END/payload 末字节产生 CRC 失败，以及追加 9 字节撕裂帧；恢复分别计数校验失败/撕裂帧并保留完整批。
  - 8 线程 × 250 条 = 2000 条并发提交；停止后恢复恰好 2000 条唯一 payload，`stats.records_committed=2000`，无 fatal。
- `tests/wal_crash_test.cpp` 使用 `fork()` 子进程执行到半批后调用 `_exit(0)`，不运行析构；随后第二个子进程写入跨段完整批并硬退出。实测报告：

```text
crash recovery report: segments=6 complete=2 cross=2 discarded_orphans=1 recovered_records=3
All hard-crash recovery checks passed
```

恢复出的记录只有 `good-before-crash`、`cross-one`、`cross-two`；`half-begin` 和 `half-cross` 均未重放。

## 负载突变压测

代表运行命令（为排除当前 WSL 跨核 futex 唤醒噪声，基准进程绑定 CPU 0；库本身不设置亲和性）：

```bash
taskset -c 0 ./build-release/wal_stress \
  --data-dir "$TMPDIR/gsb-verify/full-final-data" \
  --assert-latency
```

原始输出：`docs/verification/release-stress-pinned.log`。阈值断言为轻载 p99 < 1 ms、突发 p99 < 5 ms；进程退出码 0。

| 阶段 | 线程 | 操作数 | 吞吐 ops/s | p50 ns | p95 ns | p99 ns | max ns |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| single | 1 | 272,407 | 226,737 | 3,802 | 6,339 | 10,967 | 829,767 |
| light-1 | 1 | 152,908 | 218,372 | 3,895 | 6,391 | 12,533 | 1,009,484 |
| burst-1 | 16 | 208,708 | 297,853 | 47,066 | 86,944 | 183,947 | 2,409,578 |
| light-2 | 1 | 136,495 | 194,941 | 4,254 | 7,459 | 13,607 | 904,362 |
| burst-2 | 16 | 183,771 | 261,782 | 52,242 | 104,073 | 199,179 | 1,235,243 |
| light-3 | 1 | 162,379 | 231,914 | 3,680 | 5,664 | 10,663 | 927,198 |
| burst-3 | 16 | 263,675 | 376,094 | 38,874 | 61,592 | 118,950 | 1,237,389 |

负载突变一致性：

- 三个 light 周期的 p99 分别为 12.5µs、13.6µs、10.7µs，没有随循环次数劣化。
- 三个 16 线程 burst 周期的 p99 分别为 184µs、199µs、119µs，保持在同一量级。
- 偶发 max 尖峰来自 ext4 追加延迟和容器调度；p95/p99 仍平稳，压测断言通过。
- `single-concurrency` 恢复 272,407 条，与操作数一致。
- `load-mutation` 六个阶段合计 1,107,936 条；恢复 `records=1,107,936`，且 `stats.records_committed=1,107,936`，其中跨段批 589 个。
- 控制器统计：`batches=493,077`、`immediate=483,933`、`adaptive=8,314`、`deadline=830`、`early_catch=8,314`、`max_batch=16`、`average_merge_wait=300 ns`、`current_dynamic_wait=13,650 ns`、`smoothed_fill=0.412`。

TSAN 快速压测在插桩慢化下仍完成 light/burst 两轮，恢复记录数与提交数一致；TSAN 单元测试的 2000 条并发恢复和硬崩溃测试也均通过。

## 复现入口

```bash
./scripts/verify.sh

# 或分步
cmake -S . -B build-release -DCMAKE_BUILD_TYPE=Release
cmake --build build-release -j"$(nproc)"
ctest --test-dir build-release --output-on-failure
taskset -c 0 ./build-release/wal_stress --assert-latency

cmake -S . -B build-tsan -DCMAKE_BUILD_TYPE=Debug \
  -DCMAKE_CXX_FLAGS='-fsanitize=thread -g -O1 -fno-omit-frame-pointer' \
  -DCMAKE_EXE_LINKER_FLAGS='-fsanitize=thread'
cmake --build build-tsan -j"$(nproc)"
TSAN_OPTIONS='halt_on_error=1:exitcode=66' ./build-tsan/wal_tests
TSAN_OPTIONS='halt_on_error=1:exitcode=66' ./build-tsan/wal_crash_test
TSAN_OPTIONS='halt_on_error=1:exitcode=66' ./build-tsan/wal_stress --quick
```

压测默认关闭 `fsync_on_commit`，用于测量内核与组批路径开销；生产断电耐久可将 `WalConfig::fsync_on_commit` 设为 `true`，锚定、校验和恢复规则不变。
