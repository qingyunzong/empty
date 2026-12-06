# bcache C++17 桶代际失效与 PI 写回库

本目录提供仅依赖 C++17 标准库和 pthread 的可嵌入实现，覆盖：

- `bcache::IntervalBPlusTree<Generation>`：按 LBA 区间排序的分裂式 B+ 树，叶子双向链表，记录 `(start_lba, end_lba, bucket_idx, gen)`。
- `bcache::BucketTable<Generation>`：桶状态、16 位优先级、脏字节记账和代际递增；支持 `uint8_t`/`uint16_t` 回绕 GC 阈值。
- `bcache::PriorityBucketAllocator<Generation>`：带位置索引的小顶堆、空闲桶栈和脏桶保护；脏桶不会进入可驱逐堆。
- `bcache::WritebackPiController`：以目标脏字节数为设定值的 PI 控制器，包含速率上下限、周期预算和积分可行域抗饱和。
- `bcache::DirtyKeyScanner`：基于有序区间表的脏 LBA 合并、升序批取和落盘后裁剪。
- `bcache::WritebackCacheEngine`：把桶存储、代际索引、分配器、脏扫描器、PI 控制器和 `BlockBackingDevice` 组合为线程安全的写回缓存门面。

## 构建与测试

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Debug
cmake --build build --parallel
ctest --test-dir build --output-on-failure
./build/bcache_tests
```

库目标 `bcache_core` 使用以下严格选项编译：

```text
-Wall -Wextra -Wconversion -Werror
```

测试程序包含 10 个组，其中必测场景为：

- `generation-wrap-uint8-aba` 与 `generation-wrap-uint16-aba`：代际即将回绕时全树 GC 删除旧 `gen` 键，随后回绕到 `0` 的新键不会与旧 ABA 指针混淆。
- `engine-generation-wrap-gc-aba`：通过引擎分配压力触发 16 位代际回绕前 GC，并验证旧 LBA 回源后端数据正确。
- `pi-burst-convergence-anti-windup`：40 MiB 突发写入、64 MiB 容量、10% 目标下的离散 PI 仿真，检查目标带进入、速率边界、周期跳变、方向反转和饱和恢复。
- `engine-pi-writeback-loop`：在真实引擎中按虚拟周期调用 PI 控制器和有序扫描刷盘，验证预算钳制、脏量收敛以及 384 个连续 LBA 的逐字节落盘一致性。
- `concurrent-flush-owner-overwrites`：4 个写线程拥有互不相交的 LBA 集合并反复覆写，2 个刷盘线程并发运行；结束后逐字节比较后端和缓存与期望载荷。
- `concurrent-same-block-no-torn-bytes`：4 个线程并发覆写同一个 LBA，2 个刷盘线程并发落盘；验证后端块和缓存块均为完整一致的单次写入值。

## 嵌入示例

```cpp
#include "bcache/bcache.hpp"

using namespace bcache;

int main() {
    EngineConfig config;
    config.bucket_count = 32;
    config.bucket_size_bytes = 64U * 1024U;
    config.lba_size_bytes = 4096;
    config.writeback_percent = 10.0;

    auto backing = std::make_unique<MemoryBackingDevice>(1ULL << 20);
    WritebackCacheEngine engine(config, std::move(backing));

    std::vector<uint8_t> block(config.lba_size_bytes, 0x5A);
    engine.write_block(0, block);
    engine.run_pi_writeback_cycle(0.1);
    engine.flush_all();
}
```

## 关键不变量

- 读路径只接受 `record.generation == bucket_table.generation(bucket)` 的索引记录；代际递增后旧记录立即成为逻辑未命中。
- 桶处于脏状态或 `dirty_bytes != 0` 时，分配器拒绝驱逐。
- 后端写入成功后才清除对应脏区间和区域脏标记；刷盘按 LBA 升序合并相邻区间并拼装为连续写。
- 所有公开引擎方法由同一把 `std::mutex` 串行化；组件本身可在单线程嵌入场景直接使用。
