# perfcollect

`perfcollect` 是一个只依赖 C++17 标准库和 `<atomic>` 的嵌入式
`perf_event` 多核采集库。它提供：

- 2 次幂容量的单生产者/单消费者（SPSC）记录环，支持完整帧跨物理环尾回绕。
- 按 `(timestamp, cpu, sequence)` 严格全序交付的逐核水位线归并器。
- 按归并后时间序应用 `MMAP2` 的虚拟地址区间树，支持覆盖替换和区间删除拆分。
- 环形满溢时按 sample id 自动合并 `PERF_RECORD_LOST(id, lost_count)`。

头文件位于 `include/perfcollect/`，测试位于 `tests/perf_collector_test.cpp`。

## 快速使用

```cpp
#include "perfcollect/address_space.hpp"
#include "perfcollect/ordered_events.hpp"
#include "perfcollect/ring_buffer.hpp"

perfcollect::PerfRingBuffer ring(1U << 16U);
auto producer = ring.producer();
auto consumer = ring.consumer();
perfcollect::OrderedEvents ordered(cpu_count);
perfcollect::AddressSpaceResolver resolver;

perfcollect::PerfEvent event;
while (consumer.pop(event) == perfcollect::PopResult::Record) {
    ordered.push(event);
}

auto deliver = [&resolver](const perfcollect::PerfEvent& merged) {
    if (merged.type ==
        static_cast<std::uint32_t>(perfcollect::PerfRecordType::Mmap2)) {
        resolver.apply(merged);
    } else if (merged.type ==
               static_cast<std::uint32_t>(perfcollect::PerfRecordType::Sample)) {
        auto hit = resolver.resolve(merged.ip);
        // hit->mapping->module, hit->offset
    }
};

ordered.drain(deliver);
```

每个 CPU 只能创建一个 `Producer` 和一个 `Consumer`。生产者线程只调用
`Producer::push()` / `flush_lost()`，消费者线程只调用 `Consumer::pop()`。
`OrderedEvents` 和 `AddressSpaceResolver` 由同一个下游线程独占调用。

## 记录格式

所有帧以 8 字节 `PerfEventHeader` 开始，`header.size` 等于完整帧长度且为
8 的倍数：

| 偏移 | 字段 |
| ---: | --- |
| 0 | `u32 type` |
| 4 | `u16 misc` |
| 6 | `u16 size` |
| 8 | `u64 timestamp` |
| 16 | `u64 sequence` |
| 24 | `u64 id` |
| 32 | `u32 cpu` |
| 36 | `u32 pid` |
| 40 | `u32 tid` |
| 48 | 类型相关载荷，字符串名称按 8 字节零填充 |

类型编号采用 Linux perf 的数值：`LOST=2`、`COMM=3`、`EXIT=4`、`FORK=7`、
`SAMPLE=9`、`MMAP2=10`。公共元数据让所有类型都能携带 `PERF_SAMPLE_TIME`
对应的时间戳，因此 `MMAP2`、`COMM`、`FORK/EXIT` 和 `LOST` 也能参与同一时间序。
该帧是库内的规范化 8 字节对齐格式，不是对内核原始 sample payload 布局的逐字节替换。

## 环形缓冲

`PerfRingBuffer` 用单调递增的逻辑字节位置模拟 perf mmap 页头中的
`data_head` / `data_tail`；容量始终是 2 次幂，相当于 `data_size`。

- 生产者先写完整帧，再以 `release` 发布 `data_head`。
- 消费者以 `acquire` 读取 `data_head`，把一个可能跨环尾的帧从两段
  `memcpy` 拼成完整帧，随后以 `release` 推进 `data_tail`。
- 可用空间不足时不会写半帧：本次记录计入待报告的 LOST 数，按 id 合并后
  在空间允许时立即尝试写出 `PERF_RECORD_LOST`。
- 采集停止且不再调用 `push()` 时，生产者应循环调用 `flush_lost()` 直到
  `pending_lost_count() == 0`。

`RingStats` 可用于守恒校验：

```text
offered == data_published + dropped_events
lost_counts_reported == dropped_events
bytes_written == frame_bytes_read
```

以上等式在环被完全排空、待报告 LOST 清零且无损坏帧时成立。

## 水位线归并

`OrderedEvents` 为每个活跃 CPU 维护最新观测时间戳，水位线为：

```text
watermark = min(latest_observed(cpu) for cpu in active_cpus)
```

归并堆按 `timestamp`、`cpu`、`sequence` 依次比较。仅交付
`timestamp <= watermark` 的事件；其中严格小于水位线的事件立即交付，
等于水位线的事件要等所有活跃 CPU 都推进到严格大于该时间戳后才交付。
这是保证同时间戳 `cpu` 次序所必需的：某 CPU 的环里可能还有同一时间戳的
下一条记录尚未搬入堆。调用方可使用 `advance_cpu()` 表示已确认的安全前沿，
并在某核确定不会再有输入后调用 `set_cpu_active(cpu, false)`。

`drain_all()` 只应在所有生产停止后调用，它按同一堆顺序排空剩余事件，并继续
检查键严格递增；重复键或时间序回退会抛出 `std::logic_error`。

## 地址空间

`MappingIntervalTree` 是按键有序的非重叠地址区间树。`insert()` 是替换操作：
若新映射覆盖旧区间，旧区间会保留左侧、右侧，或在中间覆盖时拆成左右两块，
同时按地址差修正 `pgoff`。`remove()` 执行相同的拆分删除。

`AddressSpaceResolver::apply()` 只处理 `MMAP2`：

- `length > 0` 且无 `kMmapEntryRemoved`：新增或替换地址区间。
- `kMmapEntryRemoved`：删除指定区间。
- `length == 0`：删除包含 `addr` 的映射。

因为调用方严格按照 `OrderedEvents` 的输出顺序应用映射和解析 sample IP，
后发生的映射不会错误地作用于更早的 `SAMPLE`。

## 构建与测试

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=RelWithDebInfo
cmake --build build -j
ctest --test-dir build --output-on-failure
```

测试启用 `-Wall -Wextra -Wconversion -Werror`，覆盖：

- 六类记录的编解码、填充破坏检测和损坏帧拒绝。
- 跨物理环尾帧的两段拼接与消费。
- 环形满溢后的 LOST 合并、LOST 预刷新与数据帧隔离、读写字节守恒。
- 水位线阻塞、同时间戳 `cpu`/`sequence` 次序、严格单调交付。
- 地址覆盖替换、左右拆分删除和符号模块解析。
- 8 核并发高速生产、消费者先停顿制造每核真实满溢、高频 `MMAP2` 切换、
  `COMM`/`FORK`/`EXIT`/`LOST` 混合，并同时验证：
  - 全量交付键严格递增；
  - 零结构损坏、零解码损坏；
  - 每个环的 LOST 计数与写入/读取计数守恒；
  - 所有实测 sample 的模块与偏移符合归并后的独立参考地址模型。
