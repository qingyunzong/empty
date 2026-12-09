# GSB WAL Batch Kernel

可嵌入的 C++20 本地 Write-Ahead Log 微批内核，面向三个目标：

- 单并发路径不支付固定合并等待，Release + 绑核压测中位延迟为微秒级。
- 高并发突发时按活动提交者、队列占用、批填充反馈动态选择短合并窗口，并在批满、所有活动提交者已入批或到达硬上限时立即冲刷。
- 每个微批使用 `BEGIN/DATA/END` 锚定、逐帧 CRC 与批聚合 CRC；批次可跨越多个 segment 滚动点。恢复时只重放 END 与计数/字节数/聚合校验全部匹配的完整批，孤立 BEGIN、损坏 END 和撕裂尾帧对应的半批一律丢弃。

## 目录

- `include/gsb/wal_batch_kernel.hpp`：公共 API、配置、统计与恢复类型。
- `src/wal_batch_kernel.cpp`：帧编解码、CRC32、分段扫描状态机、动态等待策略和线程化提交内核。
- `tests/wal_tests.cpp`：策略边界、跨段锚点、半批重启、校验损坏、撕裂帧和并发精确恢复。
- `tests/wal_crash_test.cpp`：`fork()` + `_exit()` 硬崩溃与重启恢复测试。
- `tools/wal_stress.cpp`：单并发和 light/burst 负载突变压测，输出延迟分位、批统计和恢复计数。
- `scripts/verify.sh`：Release/CTest、完整压测和 ThreadSanitizer 一键验证。
- `docs/VERIFICATION.md`：本轮实际运行结果与复现命令。

## 构建与测试

```bash
cmake -S . -B build-release -DCMAKE_BUILD_TYPE=Release
cmake --build build-release -j"$(nproc)"
ctest --test-dir build-release --output-on-failure

# 完整负载突变压测；在 WSL/多核噪声环境可加 taskset -c 0 稳定调度
taskset -c 0 ./build-release/wal_stress --assert-latency

# ThreadSanitizer
cmake -S . -B build-tsan -DCMAKE_BUILD_TYPE=Debug \
  -DCMAKE_CXX_FLAGS='-fsanitize=thread -g -O1 -fno-omit-frame-pointer' \
  -DCMAKE_EXE_LINKER_FLAGS='-fsanitize=thread'
cmake --build build-tsan -j"$(nproc)"
TSAN_OPTIONS='halt_on_error=1:exitcode=66' ./build-tsan/wal_tests
TSAN_OPTIONS='halt_on_error=1:exitcode=66' ./build-tsan/wal_crash_test
TSAN_OPTIONS='halt_on_error=1:exitcode=66' ./build-tsan/wal_stress --quick

# 或运行完整验证脚本
./scripts/verify.sh
```

测试数据默认使用 `GSB_WAL_TMPDIR` 或 `TMPDIR` 下的 `mkdtemp` 唯一目录，不使用共享 `/tmp`。

## 嵌入示例

```cpp
#include "gsb/wal_batch_kernel.hpp"

gsb::wal::WalConfig config;
config.directory = "./wal-data";
config.segment_max_bytes = 4ULL * 1024 * 1024;
config.target_batch_records = 32;
config.max_merge_wait = std::chrono::microseconds(120);
config.fsync_on_commit = true;  // 断电耐久场景打开；基准测试可关闭

gsb::wal::WalBatchKernel wal(config);
wal.start();

const std::string record = "order-12345";
const auto outcome = wal.submit(record);  // 返回到批锚点落盘后

wal.stop();

const auto report = gsb::wal::WalBatchKernel::recover_directory(
    config.directory, [](const gsb::wal::RecoveredBatch& batch) {
        for (const auto& record : batch.records) {
            // 仅会收到校验完整的原子批；在此应用整批。
        }
    });
```

也可以直接使用 `gsb::wal::SegmentWal` 编写外部协调器或故障注入测试：`begin_batch()`、`append_record()`、`rotate_segment()`、`commit_batch()`。

## 日志格式与恢复规则

- Segment 文件名固定为 `wal-000000000000000001.log` 形式，按编号顺序扫描。
- 每帧为 36 字节小端帧头 + payload；帧头包含 magic、版本、flags、batch ID、全局帧序号、payload 长度、payload CRC32 和帧头 CRC32。
- 批序列为 `BEGIN(空 payload)`、零到多个 `DATA`、`END(24 字节锚点)`。END 记录记录数、payload 总字节数和所有 payload 的增量 CRC32。
- 帧写入按 segment 合并为一次追加；触发软滚动阈值时先冲刷旧 segment，再打开新 segment。批的活动状态不随滚动丢失，因此 BEGIN 在段 N、DATA/END 可位于段 N+1/N+2。
- 恢复时遇到不完整帧、非法帧头或 payload CRC 错误即停止当前段扫描；跨段状态继续按批次匹配。扫描结束仍未遇到合法 END 的开放批计为 `discarded_orphan_batches`；END 元数据/聚合校验失败计为 `discarded_corrupt_batches`。
- 回调只在 END 和整批校验通过后执行，因此崩溃半批不会被部分重放。

## 动态等待策略

控制器每批读取活动提交者数、队列剩余、当前批记录/字节数和到达间隔 EMA：

- 单活动提交者且无排队：立即冲刷，`min_merge_wait=0` 时不增加固定延迟。
- 所有已进入的活动提交者都已进入当前批/队列：立即冲刷，避免无谓等待。
- 仍有提交者尚未入队或存在突发压力：在 `[min_merge_wait, max_merge_wait]` 内选择短捕获窗口；高压力使用更短窗口，中等压力允许适度合并。
- 达到目标记录数/字节数、硬上限、硬截止时间或等待期间补齐活动提交者时提前结束。
- 最近批填充率通过 EMA 反馈缩放后续窗口：高填充缩短窗口，持续低填充且有压力时轻微延长。

`KernelStats` 暴露 immediate/adaptive/deadline/early-catch 批次数、最大批大小、平均合并等待和当前动态窗口，便于压测与线上观测。

## 验证结论

本轮在当前容器中完成 Release CTest、真实硬崩溃测试、完整 3 轮 light/burst 负载突变压测、ThreadSanitizer 单元/崩溃/压测。关键数据和原始命令见 `docs/VERIFICATION.md`。
