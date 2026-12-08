# Sequence Barrier 与 WAL 重放协调内核设计

## 1. 要解决的问题

多线程内存表通常先原子分配递增序号，再由不同协程并行完成键值编码、内存表写入和 WAL 缓冲区写入。完成顺序可能与序号顺序相反：

```text
sequence 1: 分配 ---------------- 写入内存表/WAL ---- 完成
sequence 2: 分配 ---- 写入内存表/WAL -- 完成
sequence 3: 分配 ---- 写入内存表/WAL -- 完成
```

如果读者直接扫描内存表，就可能看到序号 2、3 已写入而序号 1 尚未完成的中间状态，形成“序号跳洞”的撕裂快照。

本内核把两个职责分开：

- `SequenceBarrier`：维护已完成序号的最长连续前缀，向读者发布单调推进的可见水位。
- WAL 编解码与重放协调器：保证日志帧可校验、可截断、可按序号归约，并在崩溃后恢复确定性状态。

## 2. 模块划分

| 文件 | 职责 |
| --- | --- |
| `include/sb/sequence_barrier.hpp` | 原子序号分配、乱序完成集合、连续可见水位、等待与 RAII lease |
| `include/sb/wal_codec.hpp` | 32 字节帧头、小端编码、CRC32-IEEE、严格帧解码与记录类型 |
| `include/sb/wal.hpp` | 内存/文件 WAL sink、普通并发 `WalLog`、按序号有序追加的 `OrderedWalLog` |
| `include/sb/wal_replay.hpp` | 帧流扫描、乱序记录协调、连续前缀/全量有序两种重放策略、状态归约 |
| `include/sb/versioned_memtable.hpp` | 追加式版本记录与按快照序号归约的内存表参考实现 |
| `include/sb/sequence_wal_engine.hpp` | 组合屏障、有序 WAL、版本表、快照读取和文件恢复的可嵌入门面 |
| `tests/` | 屏障、编解码、WAL 重放、引擎并发与崩溃恢复测试 |
| `examples/basic_usage.cpp` | 最小嵌入用法和文件 WAL 恢复演示 |

核心库只依赖 C++20 标准库与 POSIX 文件接口；`FileWalSink` 在 Unix 上使用 `open/write/fsync`，并为非 Unix 平台保留 `std::ofstream` 后备实现。

## 3. Sequence Barrier 协议

序号从 1 开始，分配路径是单个原子递增：

```cpp
Sequence sequence = barrier.allocate();
```

每个序号的拥有者在该操作的内存表记录和 WAL 帧都已完成后调用：

```cpp
barrier.publish(sequence);
```

`publish` 将序号放入乱序完成集合，然后从当前可见水位 `V` 检查 `V+1, V+2, ...` 是否已经完成，直到遇到第一个缺口。推进后的水位使用 release store 发布；读者使用 acquire load 读取：

```cpp
Sequence snapshot = barrier.visible();
```

因此满足：

```text
visible() = max { V | 1, 2, ..., V 均已到达终态 }
```

不变量包括：

- 可见水位单调不减。
- 只有 `sequence <= visible()` 的操作对快照读者可见。
- 后完成的高序号不会越过尚未完成的低序号。
- 当低序号完成后，屏障会一次性推进所有已经完成的连续高序号。
- `publish` 之前的内存表/WAL 写入通过 release/acquire 与屏障推进建立 happens-before。

分配和读者读取是原子热路径；乱序完成集合使用短互斥临界区，不包裹键值编码、内存表数据准备或 WAL payload 构造。

`SequenceLease` 提供 RAII：正常路径显式 `publish()`；异常或提前退出时析构调用 `discard()`，避免一个已分配序号永久阻塞前缀。生产引擎中若操作失败，应先写入 `WalOp::Abort` 终止记录，再对该序号调用 `publish()`，使 WAL 与屏障都能跨过该序号。

## 4. WAL 帧格式

每个帧由 32 字节小端帧头和连续 payload 组成：

```text
偏移  长度  字段
0     4     magic = "SBWL"
4     2     version = 1
6     2     header_size = 32
8     1     record_type: Put=1, Delete=2, Abort=3
9     1     flags
10    2     reserved
12    8     sequence，uint64 LE
20    4     key_length，uint32 LE
24    4     value_length，uint32 LE
28    4     CRC32-IEEE，覆盖 [0,28) 帧头和全部 payload
32    ...   key bytes + value bytes
```

解码器区分：

- `NeedMoreHeader` / `NeedMorePayload`：崩溃造成的截断尾。
- `BadMagic` / `UnsupportedVersion` / `BadHeaderSize`：帧边界或格式不合法。
- `UnknownOperation` / `PayloadTooLarge` / `InvalidRecord`：语义或限制错误。
- `BadChecksum`：介质损坏或写入撕裂。

任何未通过校验的帧都不会被应用；重放扫描停在第一个不可恢复帧，并报告有效字节数和尾部字节数。

## 5. 并发 WAL 写入协调

`WalLog` 允许各线程先在本地编码完整帧，再在短临界区内串行写入完整帧，保证单条帧不会与其他帧字节交错。

`OrderedWalLog` 进一步按记录序号合并就绪帧：

1. 各线程并行编码自己的帧。
2. 线程将 `(sequence, frame)` 放入待写映射。
3. 协调器只从 `next_expected` 开始写出连续帧段。
4. 高序号帧可以先在映射中等待，但物理日志不会出现高序号先于低序号的顺序。
5. 调用方等待自己的序号已被连续段写出；需要持久化时，在连续帧段写完后统一 `fsync`。

这使单文件 WAL 的正常顺序与序号顺序一致，同时把昂贵的编码和键值准备留在锁外。

## 6. 读取快照

引擎读取顺序为：

```cpp
Sequence snapshot = engine.barrier().visible();
auto state = engine.memtable().materialize(snapshot);
```

`VersionedMemTable` 保留追加式版本记录。物化时只选择 `sequence <= snapshot` 的记录，并按序号递增归约同一 key：

- `Put`：写入最新 value。
- `Delete` / `Abort`：形成 tombstone，最终状态中删除 key。

由于屏障保证 `snapshot` 之前的所有序号都已完成发布，而发布发生在内存表追加之后，读者不会看到尚未写完的低序号或被高序号提前覆盖的撕裂版本。

## 7. 崩溃重放

`WalReplayCoordinator` 支持两种策略：

### `ContiguousPrefix`

- 序号等于 `next_expected` 时立即应用。
- 更大的已验证记录进入 pending map。
- 每应用一个序号后，持续排空连续 pending。
- 遇到缺口时保留后续记录，不跨越缺口应用。

该策略与 Sequence Barrier 的可见前缀语义完全对应，适合 `OrderedWalLog` 生成的有序 WAL 和崩溃只产生尾部截断的场景。

### `SortedAvailable`

- 收集所有 CRC 合法帧。
- `finish()` 时按序号升序应用。
- 适合来自多个日志段、并发缓冲区或物理顺序不确定的 WAL；对全量 Put/Delete 记录可恢复所有已校验 durable 操作。

`replay_wal_file` 顺序扫描帧；遇到截断、坏 magic 或 CRC 错误立即停止。恢复结果包含：

- 解码帧数、应用数、重复数、缓冲数。
- 最后应用序号和最大序号。
- 停止原因、有效字节数、尾部字节数。

引擎的 `recover_from_file` 会把重放记录装入新的 `VersionedMemTable`，并把屏障基线重置到日志最大序号之后，使重启后的新分配不会与旧 WAL 序号冲突。

## 8. 已验证场景

当前测试覆盖：

- 乱序发布 `3 -> 2 -> 1` 时水位保持 0，最后一次推进到 3。
- 显式丢弃失败序号后连续前缀仍可推进。
- 屏障等待、超时和 RAII lease。
- 16 线程 × 2500 次并发分配/发布，观察者持续检查屏障不变量。
- CRC32 标准向量、UTF-8/内嵌 NUL 往返、截断头/载荷、坏 magic、坏版本、坏 CRC、payload 限制。
- 物理帧顺序为 `2,3,1` 时重放仍按 `1,2,3` 归约，同 key 最终值正确。
- 截断最后一帧、翻转中间帧 CRC、缺口策略差异。
- 8 个解析线程 × 200 条记录并发调用同一个 `WalReplayCoordinator::ingest`，1600 条乱序记录最终全部按连续序号应用。
- 8 线程 × 100 次真实文件 `OrderedWalLog` 并发写入，校验物理序号严格递增并完整重放。
- 确定性撕裂窗口：慢序号 1 未发布时，读者持续看不到 key-1/2/3；释放后立即看到完整前缀。
- 12 写线程 × 400 次同一 `counter=sequence` 更新与 4 个并发读者；每个快照的 counter 必须等于其屏障水位。
- 8 线程 × 40 个唯一 key 的文件 WAL，干净关闭后恢复状态与崩溃前快照完全相等。
- 追加 64 字节垃圾尾部后，已提交记录仍完整恢复。
- 截断最后一帧 12 字节后，`ContiguousPrefix` 恰好恢复前 99 条。
- Delete 记录重放为 tombstone。

验证命令：

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
ctest --test-dir build --output-on-failure
./build/sb_demo
```

额外 sanitizer 验证已通过：

```bash
cmake -S . -B build-asan \
  -DCMAKE_CXX_FLAGS="-fsanitize=address,undefined -fno-omit-frame-pointer -g"
cmake --build build-asan -j
ctest --test-dir build-asan --output-on-failure

cmake -S . -B build-tsan \
  -DCMAKE_CXX_FLAGS="-fsanitize=thread -fno-omit-frame-pointer -g"
cmake --build build-tsan -j
ctest --test-dir build-tsan --output-on-failure
```

在受限沙箱中 LeakSanitizer 可能报告无法在 ptrace 环境工作；可对测试进程设置 `ASAN_OPTIONS=detect_leaks=0` 后继续验证 AddressSanitizer/UBSan 的内存与未定义行为检查。

## 9. 嵌入方式

- 只需要屏障：直接复制 `include/sb/sequence_barrier.hpp`，无额外源码。
- 需要 WAL：复制 `include/sb/` 下全部头文件；库为 header-only INTERFACE target，也可把 `include/` 加入 include path。
- 接入已有内存表：在每次“键值写入 + WAL 帧完成”后调用 `barrier.publish(seq)`；读者先取 `barrier.visible()`，再只扫描/物化 `seq <= snapshot` 的版本。
- 接入已有 WAL：让每条记录使用同一帧编码和 CRC；恢复时使用 `WalReplayCoordinator` 或 `replay_wal_file`，按业务选择连续前缀或全量有序策略。
