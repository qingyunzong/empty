# dm-cache SMQ 多队列策略与写回状态机

零第三方依赖的 C++17 可嵌入库，实现 Linux `dm-cache` 默认 SMQ（Stochastic Multi-Queue）思想中的：

- Clean/Dirty 双组、每组 64 级 Cache Queue；
- 双倍容量 Hotspot Queue 与粗粒度区域聚合；
- Tick 衰减、确定性随机抖动和顺序扫描检测/节流；
- `PROMOTE`、`DEMOTE`、`WRITEBACK`、`PASSTHROUGH` 迁移决策；
- WriteBack / WriteThrough 下的 `CLEAN` / `DIRTY` / `MIGRATING` 状态机；
- 每块锁与条件变量协调并发读写、飞行中写回和覆写；
- 脏块高水位批量回写；
- CRC 保护的元数据位图、崩溃快照与恢复重放；
- Zipf 热点＋全盘/突发顺序扫描混合负载对比测试、并发一致性测试和掉电恢复测试。

库本身只依赖 C++17 标准库和 Linux 线程支持。`SmqPolicy` 是纯元数据/策略核心；`SmqEngine` 是带内存 SSD/HDD 镜像的可运行参考存储引擎，嵌入真实块设备时可将镜像拷贝替换为 bio/块设备 I/O，保留策略与状态迁移接口。

## 目录

- `include/smq/smq.hpp`：统一公开入口。
- `include/smq/types.hpp`：配置、状态、决策和统计类型。
- `include/smq/rng.hpp`：确定性 SplitMix64 随机数与抖动。
- `include/smq/policy.hpp` / `src/policy.cpp`：64 级双队列、Hotspot 索引、扫描检测、衰减和迁移决策。
- `include/smq/metadata.hpp` / `src/metadata.cpp`：带 CRC32 的元数据/脏位图编解码。
- `include/smq/engine.hpp` / `src/engine.cpp`：线程安全参考引擎、写回状态机、水位控制和崩溃恢复。
- `tests/test_smq.cpp`：单元、状态机、并发、TSan 友好的压力和崩溃恢复测试。
- `tests/benchmark.cpp`：SMQ 与普通 LRU 的同负载对比基准。
- `tests/trace_util.*`：可复现 Zipf＋顺序扫描负载和 LRU 对照实现。

## 构建与测试

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Debug
cmake --build build -j
ctest --test-dir build --output-on-failure
./build/smq_bench
```

CMake 对 `smq`、`smq_tests` 和 `smq_bench` 均启用：

```text
-Wall -Wextra -Wconversion -Werror
```

也可以单独运行：

```bash
./build/smq_tests
./build/smq_bench
```

## 快速使用

```cpp
#include "smq/engine.hpp"

int main() {
    smq::EngineConfig config;
    config.device_blocks = 1'048'576;
    config.block_size = 4096;
    config.policy.cache_blocks = 4096;
    config.policy.hotspot_slots = 8192;
    config.policy.cache_mode = smq::CacheMode::WriteBack;

    smq::SmqEngine engine(config);
    std::vector<std::uint8_t> block(config.block_size, 0x5a);

    engine.write_block(0, block);
    auto read_back = engine.read_block(0);
    engine.flush_all_dirty();

    auto snapshot = engine.snapshot();
    auto recovered = smq::SmqEngine::recover(config, snapshot);
    recovered->recover_after_crash();
}
```

只使用策略核心时，可直接调用 `SmqPolicy::plan_access()`，根据返回的 `AccessPlan` 执行实际 I/O，再调用 `complete_promotion()`、`complete_writeback_retain()`、`complete_writeback_evict()` 或 `complete_eviction()` 完成状态迁移。

## 关键语义

- Cache Queue 的桶号为 `0..63`，桶内按 LRU 顺序维护；访问、衰减和抖动会重新计算优先级并移动节点。
- Hotspot 按 `block / region_blocks` 聚合命中数；容量默认为 `2 * cache_blocks`，满时从最低优先级桶的最旧区域淘汰。
- 衰减使用整数比例（默认每老化周期保留 50% 或 75% 分数），并加入由种子和访问序列决定的小幅抖动，避免多个队列条目在同一时刻同步降级。
- 顺序扫描由相邻块运行长度识别；达到 `scan_threshold` 后，扫描访问只透传并记录扫描节流窗口，不触发 Cache 晋升。
- 写回模式下写命中立即把块置为 `DIRTY` 并进入 Dirty 队列；回写开始时进入 `MIGRATING`，数据完整落到主盘后可保留为 `CLEAN`，或在槽位替换路径中完成 `WRITEBACK -> DEMOTE -> PROMOTE`。
- 写透模式下写数据同时进入主盘，缓存块保持 `CLEAN`。
- 同一 `BlockId` 的读写和迁移由独立运行时互斥量/条件变量串行协调；命中 `MIGRATING` 的请求会等待迁移完成后再读取一致副本。
- Dirty 比例达到高水位后，`flush_to_low_watermark()` 按最冷 Dirty 桶批量回写，直到低于低水位。
- 崩溃快照包含主盘镜像、SSD 缓存镜像和 CRC 元数据；恢复时校验 CRC、重建映射与脏位图，并对所有 `DIRTY` 位重放写回。崩溃点可通过 `set_io_hook()` 在写回前后注入。

## 已验证结果

对抗混合负载（60 轮，每轮 256 次 Zipf 热点访问＋2048 个连续扫描块，缓存 256 块、热点空间 512 块）的确定性结果：

```text
Zipf   SMQ 13564/15360 (88.31%)  LRU 10310/15360 (67.12%)
Scan   SMQ 14737/122880 (11.99%) LRU 4297/122880 (3.50%)
Total  SMQ 28301/138240 (20.47%) LRU 14607/138240 (10.57%)
```

`smq_tests` 覆盖元数据 CRC 损坏、64 桶级别和衰减、随机抖动边界、扫描旁路、SMQ/LRU 命中率断言、WriteBack/WriteThrough 状态、脏块先回写再淘汰、高水位降速、9 个线程以上的并发覆写/读取/回写，以及写回中途崩溃后的元数据和主盘一致性。

除常规 Debug/Release CTest 外，代码还通过了纯 ThreadSanitizer 运行以及 AddressSanitizer＋UndefinedBehaviorSanitizer 运行；重复执行测试未出现偶发失败。
