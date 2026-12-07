# dm-snapshot 异常表引擎（C++17 标准库实现）

模拟 Linux Device Mapper `dm-snapshot` 持久化异常存储（Persistent
Exception Store）的嵌入式引擎：在独立 COW 字节设备上以「元数据区 +
数据块」交替布局增量记录 `(old_chunk, new_chunk)` 写时复制映射，支持多份
独立快照、读重定向/原卷回落、逆序在线合并与任意步骤掉电后的幂等恢复。

仅依赖 C++17 标准库（`<fstream>`/`<filesystem>`/`<thread>` 等），不依赖
任何第三方库；线程支持使用平台 `pthread`（CMake 自动链接）。

## 目录结构

```
include/dm_snapshot/
  byte_device.hpp      # ByteDevice 抽象 + MemoryByteDevice / FileByteDevice
  exception_store.hpp  # 持久化头、16 字节异常项、布局几何、扫描/恢复/分配
  snapshot.hpp         # OriginVolume、Snapshot（读重定向/COW/合并）、SnapshotFleet
src/
  byte_device.cpp
  exception_store.cpp
  snapshot.cpp
tests/                 # 零依赖迷你测试框架 + 23 个测试用例（CTest 注册）
CMakeLists.txt         # 静态库 dm_snapshot + 测试可执行 dm_snapshot_tests
```

## COW 卷布局

设块大小为 `chunk_size`（字节），循环参数为 `M`（每个元数据区存放的异常
条数，同时也是每个循环跟随的 data chunk 数）。约束：`M * 16 <= chunk_size`。

```
chunk 0                持久化头（占满一个 chunk，前部 24 字节有效）
cycle k = 0,1,2,...:
  meta chunk  metaChunk(k)    = 1 + k*(M+1)      （1 个元数据区 chunk）
  data chunk  dataChunk(k,j)  = metaChunk(k)+1+j  （M 个数据 chunk，j=0..M-1）
```

持久化头（小端）：

| 偏移 | 长度 | 字段 |
| --- | --- | --- |
| 0 | 8 | 魔数 `"DM-SNAP1"` |
| 8 | 4 | 版本号 `1` |
| 12 | 4 | 有效标志（bit0 = 1） |
| 16 | 4 | `chunk_size` |
| 20 | 4 | `M`（布局几何，便于重开自描述） |
| 24.. | — | 保留零填充 |

每个元数据区按槽位 `j=0..M-1` 存放 `M` 条 16 字节记录：
`u64 old_chunk | u64 new_chunk`。槽位 `j` 的记录与数据块
`dataChunk(k,j)` 严格配对，因此 `new_chunk` 可由位置校验，撕裂/损坏记录
可被识别并修复。前向扫描遇到全零 `(0,0)` 哨兵即终止该元数据区扫描。

## 写前 COW 协议（崩溃安全顺序）

对原卷 chunk `c` 执行写前，`Snapshot::protectChunk(c)`：

1. 查自身异常表；命中说明该快照已保存过旧块，直接返回（重复写不产生新
   异常，每 chunk 至多一条映射）。
2. 未命中：从原卷读取当前旧块，分配下一个规范空闲槽位 `(k,j)`。
3. 把旧块完整写入配对数据 chunk `dataChunk(k,j)` 并 `flush`（数据先落盘）。
4. 把 `(c, dataChunk(k,j))` 16 字节记录追加到元数据槽并 `flush`（提交点）。
5. 之后才覆写原卷 chunk。

元数据区写满 `M` 条后，下一次分配自动越过当前循环的 `M` 个数据块，在
`metaChunk(k+1)` 开启新元数据区，顺序与槽位严格保持。

多快照场景由 `SnapshotFleet::writeOriginChunk` 在同一把互斥锁内先对所有
快照分别执行 `protectChunk`（此时原卷仍是旧值），再把新数据写入原卷一次。
每个 `Snapshot` 持有独立 COW 设备与异常表。

## 快照读取

`Snapshot::readChunk(c, out)`：异常表命中则从对应 COW 数据块读取（快照
创建后首次覆写前的旧镜像），返回 `true`；未命中回落原卷读取，返回
`false`。不同快照即使挂载时刻不同，也各自按自身表重定向（测试覆盖了
「先挂 A 写一批、再挂 B 写另一批」的差异视图）。

## 在线合并与幂等续跑

`Snapshot::merge()` 复制当前有序表，按**追加顺序的逆序**逐条处理：

1. 从 `new_chunk` 数据块读出保存的旧块，写回原卷 `old_chunk` 并 `flush`；
2. 用一次 16 字节零写原子置零该异常项并 `flush`（合并提交标记），同时
   从内存表移除。

逆序置零使已合并槽位在每个元数据区内构成「尾部零前缀」，重启后前向
哨兵扫描恰好重建出尚未合并的连续前缀。崩溃窗口语义：

- 写回后、置零前崩溃：记录仍在，续跑重写同一旧块（内容幂等）后置零；
- 置零后崩溃：记录消失，续跑跳过该块，已合并块不会被回退或重复处理。

测试通过 `CrashDevice` 在全部设备写步骤上注入 `Before / After /
PartialChunk` 三种掉电，随后销毁引擎、用同一持久化镜像（文件测试还会
关闭并重新打开文件）`Snapshot::reopen` 并续跑，断言最终原卷与种子镜像
逐字节一致、异常表恰好收敛。

## 构建与测试

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Debug
cmake --build build -j
ctest --test-dir build --output-on-failure
# 或直接运行：./build/dm_snapshot_tests
```

一键脚本：`./scripts/run_checks.sh`。

测试共 23 个用例，覆盖任务要求的四类场景：

- 多快照并发写原卷：4 线程不相交 chunk + 6 线程重叠热写、3 份快照，
  断言各快照视图恒为种子镜像且每快照恰有 64/32 条映射（TSan 干净）。
- 跨多元数据区扩展：17 条异常跨越 5 个元数据区，逐槽断言头部偏移、
  `(old,new)` 原始字节、`metaChunk/dataChunk` 几何与重开重建。
- 任意步掉电截断恢复：写阶段 3 模式 × 31 步骤、合并阶段 3 模式 × 21
  步骤的穷举故障循环（实测 90/60 次命中崩溃），外加真实文件关闭重开
  循环与约 60 个任意截断长度镜像的恢复健壮性测试。
- 完整合并逐字节一致性：10 条跨 3 区与 20 条跨 3 区两组，合并后整卷
  与确定性种子镜像逐字节一致；并审计逆序写回/置零的物理偏移顺序、
  二次合并 no-op、合并后存储可复用。

另含设备边界/文件持久化截断、头部非法拒绝、撕裂记录修复、逆序置零前缀
可恢复性等单元测试。已用 `-Wall -Wextra -Wpedantic -Wshadow` 零警告
构建，并通过 ASan+UBSan 与 TSan 运行。

## 快速使用

```cpp
#include "dm_snapshot/snapshot.hpp"
using namespace dmsnap;

MemoryByteDevice origin_dev(64 * 4096);            // 模拟原卷
MemoryByteDevice cow_dev(28 * 4096);               // 独立 COW 卷（1+3*(8+1) chunk）
OriginVolume origin(origin_dev, 4096);
SnapshotFleet fleet(origin);
Snapshot& snap = fleet.addSnapshot(cow_dev, /*M=*/8);

std::vector<std::uint8_t> data(4096, 0xAB);
fleet.writeOriginChunk(0, data.data());            // 多快照时自动扇出 COW

std::vector<std::uint8_t> view(4096);
snap.readChunk(0, view.data());                    // 命中 COW -> 旧块

snap.merge();                                      // 逆序合并，崩溃可续跑
```
