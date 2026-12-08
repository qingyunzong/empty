# Sequence Barrier + WAL Replay Kernel

面向多线程内存表引擎的 C++20 可嵌入内核：提供连续可见序号推进器（Sequence Barrier）、带 CRC 的预写日志帧、并发有序追加器，以及崩溃后的有序重放协调器。读者只能观察到已连续完成的序号前缀；崩溃后只应用通过校验的完整日志，并按序号恢复确定性状态。

原始问题：写线程先分配递增序号再并行写内存表和日志，若高序号先完成、低序号未完成，并发读者可能扫描到序号跳洞的撕裂快照。本仓库用“原子分配 + 乱序完成集合 + 单调可见水位”解决运行时可见性，并用 WAL 帧校验和重放协调保证恢复一致性。

## 能力

- `sb::SequenceBarrier`：原子分配序号，乱序 `publish()`，推进最长连续可见前缀；支持等待、超时、诊断和 RAII lease。
- `sb::WalRecord` / `sb::encode_wal_frame`：32 字节帧头、小端编码、CRC32-IEEE、截断与损坏识别。
- `sb::WalLog`：线程安全的完整帧追加。
- `sb::OrderedWalLog`：多线程并行编码后按序号合并，物理 WAL 严格按连续序号写出。
- `sb::WalReplayCoordinator`：支持 `ContiguousPrefix` 与 `SortedAvailable` 两种重放策略。
- `sb::VersionedMemTable`：保留版本记录并按快照水位归约 Put/Delete。
- `sb::SequenceWalEngine`：组合屏障、WAL、版本表、快照读取和文件恢复的示例门面。
- 无第三方依赖；仅需 C++20、CMake 3.16+ 和 pthread。

## 构建与测试

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
ctest --test-dir build --output-on-failure
./build/sb_demo
```

四个 CTest 目标分别覆盖屏障、WAL 编解码、WAL 重放、引擎并发与崩溃恢复。测试包含 16 线程屏障压力、确定性撕裂窗口、4800 次同键快照线性一致性、真实文件并发 WAL、截断尾、CRC 损坏和崩溃恢复状态比对。

已在本机使用 GCC 15 完成 Debug/Release、`-Wall -Wextra -Wpedantic -Werror`、AddressSanitizer+UndefinedBehaviorSanitizer 和 ThreadSanitizer 验证；连续 5 轮 CTest 全部通过。

## 最小用法

```cpp
#include "sb/sequence_barrier.hpp"

sb::SequenceBarrier barrier;
const sb::Sequence first = barrier.allocate();   // 1
const sb::Sequence second = barrier.allocate();  // 2

barrier.publish(second);
assert(barrier.visible() == 0);                  // 低序号未完成，不能越过洞口

barrier.publish(first);
assert(barrier.visible() == 2);                  // 连续前缀推进到 2

const sb::Sequence snapshot = barrier.visible();
// 扫描内存表时只接受 sequence <= snapshot 的版本
```

完整引擎与 WAL 恢复：

```cpp
#include "sb/sequence_wal_engine.hpp"

auto engine = sb::SequenceWalEngine::open_file("engine.wal");
engine->submit_put("user:1", "Alice");
engine->submit_delete("user:2");

sb::SequenceSnapshot snapshot = engine->read_snapshot();

sb::RecoveryOutcome recovered =
    sb::SequenceWalEngine::recover_from_file("engine.wal");
```

## 嵌入方式

- 只需要序号屏障：复制 `include/sb/sequence_barrier.hpp`。
- 需要完整 WAL/重放：复制 `include/sb/` 下全部头文件，或将 `include/` 加入 include path。
- 接入现有内存表：在“内存表写入和 WAL 帧均完成”后调用 `barrier.publish(seq)`；读者先取 `barrier.visible()`，再过滤 `seq <= snapshot`。

详细协议、帧格式、并发顺序和崩溃语义见 [`docs/DESIGN.md`](docs/DESIGN.md)。
