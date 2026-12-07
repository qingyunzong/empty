# WAFL 风格 COW 快照与位图回收引擎

基于 C++17、无外部依赖的可嵌入存储控制器组件。实现固定块设备上的三级间接 COW 树、单 Root Inode 锚定、31 个只读快照槽位、32 位 SummaryMap 归属跟踪、快照独占空间统计、乱序删除回收，以及双银行交替超级块 CP 恢复。

## 目录

- `include/wafl/wafl_engine.hpp`：公共 API、块设备抽象、统计与校验报告。
- `src/wafl_engine.cpp`：COW 树、SummaryMap、快照回收、CP 序列化和恢复实现。
- `tests/acceptance.cpp`：31 份快照、4000 次随机覆写、240 次截断、乱序删除和 CP 前掉电回滚验收。
- `tests/unit_tests.cpp`：基础 COW、31 槽位、截断边界和掉电恢复单元测试。
- `CMakeLists.txt`：静态库 `wafl_engine` 与两个测试目标。

## 构建与验收

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
ctest --test-dir build --output-on-failure
./build/wafl_acceptance
```

Sanitizer 验证：

```bash
cmake -S . -B build-asan -DCMAKE_BUILD_TYPE=Debug \
  -DCMAKE_CXX_FLAGS='-fsanitize=address,undefined -fno-omit-frame-pointer -g' \
  -DCMAKE_EXE_LINKER_FLAGS='-fsanitize=address,undefined'
cmake --build build-asan -j
ASAN_OPTIONS=detect_leaks=0 ctest --test-dir build-asan --output-on-failure
```

## 嵌入方式

实现 `wafl::IBlockDevice` 即可接入真实块设备；仓库提供 `wafl::MemoryBlockDevice` 作为内存参考实现和测试后端。

```cpp
wafl::MemoryBlockDevice device(16384, 1024);
wafl::Config config{1024, 16384, 16};

auto volume = wafl::WaflVolume::format(device, config);
uint64_t file = volume->createFile();

const std::string payload = "Anywhere-In-Place COW";
volume->write(file, 0, payload.data(), payload.size());

uint32_t snapshot = volume->createSnapshot();
volume->checkpoint();

std::vector<char> old(payload.size());
volume->readSnapshot(snapshot, file, 0, old.data(), old.size());

auto recovered = wafl::WaflVolume::recover(device);
```

## 关键不变量

- 每个物理块对应一个 `uint32_t` SummaryMap 字；`bit 0` 属于 Active FS，`bit k`（`1 <= k <= 31`）属于快照槽位 `k`。
- 写入只分配并写入新的数据块、三级间接块、Root Inode 块和 CP 元数据代；既有归属块不被原地覆写。
- 创建快照只保存当前 Root Inode 块引用，并把所有带 Active 位的物理块同步置位对应快照位。
- 活跃覆写或截断只清除旧路径块的 Active 位；快照删除遍历该快照 Root 可达集合并清除对应快照位。
- SummaryMap 字变为 `0` 时，物理块立即回到 FreeBitmap，可被后续 COW 分配复用。
- `snapshotReclaimableBytes(k)` 精确统计满足 `SummaryMap[id] == (1u << k)` 的块，即删除快照 `k` 后可立即回收的独占空间。
- CP 使用两个交替检查点银行；每个银行包含超级块、SummaryMap 和 FreeBitmap 副本，超级块带序列号与校验和。CP 前未调用 `checkpoint()` 的变更在重新 `recover()` 后回到上一一致点。
- `verify()` 校验 `systemBlocks + summaryOwnedBlocks + freeBlocks == totalBlocks`、位图与 SummaryMap 一致性、Active/Snapshot 可达集合与归属位双向一致。

验收程序会构造槽位 `1..31` 的满额快照，执行高频随机覆写和随机截断，按 `{1, 31, 16, 2, 30, 15, 3, 29, 14, 4, 28, 13, 5, 27, 12, 6}` 乱序删除，并在未 CP 的随机写入与快照删除后模拟掉电恢复。所有存活快照均逐字节比对历史模式，且每次阶段都检查物理块、SummaryMap 与 FreeBitmap 守恒。
