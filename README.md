# csalloc — 分段缓存分配器与跨流安全回收库

一套零第三方依赖、可嵌入异构加速器运行时的 C++17 显存缓存分配器，架构对标
PyTorch 的 `CUDACachingAllocator`。所有设备相关操作都收敛到 `DeviceBackend`
抽象接口，工程内附带主机内存版 `MockBackend` 用于无硬件确定性测试；接入真实
运行时时只需实现该接口（转发到 `cudaMalloc/cudaFree/cudaEventRecord` 等）。

## 目录结构

```
include/csalloc/
  device_backend.h     # Stream / DeviceEvent / DeviceBackend 运行时抽象
  caching_allocator.h  # 公共分配器 API、配置与统计
  mock_backend.h       # 主机内存 + 手动完成事件的测试后端
src/
  caching_allocator.cpp
  mock_backend.cpp
tests/test_allocator.cpp   # 17 个用例 / 34 万余项断言
examples/embed_example.cpp # 最小嵌入示例
```

## 构建与测试

严格编译策略：`-Wall -Wextra -Wconversion -Wsign-conversion -Wpedantic -Werror`，
标准锁定 C++17、关闭编译器扩展。

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
ctest --test-dir build --output-on-failure

# 或者不依赖 CMake：
make test
```

## 核心设计

### 1. 双池 Segment 与 Best-Fit Block 管理

- 请求按 `AllocatorConfig::small_size`（对标 `kSmallSize`，默认 2 MiB）分流到
  Small/Large 两个池；小池 Segment 以 `min_segment` 起步、倍增至
  `max_grown_segment`，大池 Segment 按请求大小一次性申请。
- 每个 Segment 内部维护侵入式双向链表的 `Block`，并按“尺寸升序、地址兜底”
  放入对应归属流的 `std::set`，`lower_bound` 即得到最佳适配块。
- 切分（`carve_block_locked`）只在剩余空间不小于对齐粒度时产生尾部空闲块；
  释放时双向合并（`try_merge_neighbors_locked`），合并前显式校验前后块与当前块
  同属一个 Segment 且归属同一 Stream，从结构上杜绝跨 Segment / 跨 Stream 误并。
- `max_split_size` 碎片护栏：严格趟拒绝“切完后剩余量大于阈值”的候选块，避免
  超大块被小请求切碎形成外部碎片；护栏趟失败后依次执行自救回退，再进入放宽趟。

### 2. `record_stream` 跨流生命周期保护（limbo）

- `record_stream(ptr, B)` 把外部流 B 登记到块的 `extra_streams`（自动去重，
  登记归属流为空操作）。
- `deallocate` 时若存在外部流集合：块状态置为 `Limbo`，对每个外部流调用
  `backend.record_event` 登记未完成事件，块挂入 `limbo` 向量，并通过
  `Segment::limbo_blocks` 阻止其所在 Segment 被 `emptyCache` 回收。
- `process_events` 轮询每个 limbo 块的全部事件，只有**全部完成**才把块归还到
  原始归属流的空闲有序集合，并立即尝试双向邻块合并。
- 事件未完成期间，该地址不会出现在任何空闲集合中，因此绝不可能被其他流
  重新分配而造成覆写。

### 3. 碎片整理与 OOM 自救回退

`allocate` 在严格护栏趟无法满足请求时，按规定顺序执行：

1. `process_events()`：排空已完成的跨流事件，让 limbo 块回归并合并后重试；
2. `empty_cache()`：释放“无 allocated 且无 limbo 块”的全空闲 Segment，把物理
   显存归还运行时后重试；
3. 放宽 `max_split_size` 约束再做一次 Best-Fit；
4. 仍失败则向底层申请新 Segment；若后端抛 `bad_alloc`，外层再重复
   “排空事件 → emptyCache → 重试”，最终失败抛出 `OutOfMemoryError`。

每个回退阶段都会通过可注入的 `std::ostream` logger 输出
`active / reserved / limbo / fragmentation` 快照；`stats()` / `stats_string()`
随时提供活跃字节、保留字节、limbo 字节与碎片率
（`(reserved - active) / reserved`）。

## 公共 API 摘要

```cpp
csalloc::CachingAllocator allocator(backend, config, &std::cerr);

void* p = allocator.allocate(bytes, csalloc::Stream{1});
allocator.record_stream(p, csalloc::Stream{2});
allocator.deallocate(p);

allocator.process_events();   // 轮询并回收已完成事件的 limbo 块
allocator.empty_cache();      // 释放全空闲 Segment
csalloc::AllocatorStats s = allocator.stats();
```

## 测试覆盖

- **多流并发防覆写**：4 线程 × 200 轮栅栏同步交替分配，跨流
  `record_stream` 后释放，全程用区间注册表断言零地址重叠；ThreadSanitizer
  零数据竞争。
- **随机零泄漏零重叠**：固定种子 12000 次随机大小/流/释放操作，结束后
  `active=0`、`limbo=0`、后端 `bytes_in_use=0`、`live_allocations=0`。
- **`max_split_size_mb` 约束**：分别验证护栏触发新段、关闭护栏原位切分，
  以及大池路径下的阈值行为。
- 另含 Best-Fit/双向合并、跨 Segment/跨 Stream 不合并、limbo 多事件全部
  完成才回收、limbo 保护 Segment 不被 emptyCache 回收、两类 OOM 自救路径、
  统计与日志、非法指针拒绝等用例。

## 质量验证

- `-Wall -Wextra -Wconversion -Wsign-conversion -Wpedantic -Werror` 全绿。
- AddressSanitizer + UndefinedBehaviorSanitizer：无越界/UAF/UBSan 报告。
- ThreadSanitizer：多流并发用例零竞争。
