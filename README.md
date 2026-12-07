高吞吐服务观测代理统计横跨微秒至分钟级的尾延迟时，定宽桶会耗尽内存，而朴素采样会在服务端停顿期间漏计排队请求，导致低估 `P99.9` 的协调遗漏（Coordinated Omission）失真。为性能监控引擎交付仅依赖 C++17 标准库的嵌入式 HdrHistogram 内核。初始化接收 `lowest_discernible_value`、`highest_trackable_value` 与有效数字精度 `significant_digits`（`1..5`），以整数位运算推导子桶数（不小于 `2 * 10^d` 的最小 2 的幂）、半数掩码与 `unit_magnitude`，使任意采样值经前导零（`clz`）常数时间映射到线性计数数组，确保全量程相对误差不超过 `10^-d` 且 `64` 位计数防溢出。实现 `record_corrected_value(value, expected_interval)`：当观测值大于期望周期时，按递减步长自动补录中间遗漏样本。支持同精度与跨精度直方图的无损上界合并与差值计算，提供精确分位数查询（`p50`/`p99`/`p99.99`）与均值标准差统计，并实现 ZigZag + LEB128 零游程压缩快照编解码及坏包拦截。测试须核验量程边界映射、协调遗漏补偿前后尾延迟差异、跨精度合并守恒与截断码流拒收。

## 嵌入式 HdrHistogram 内核

仅依赖 C++17 标准库的头文件实现，位于
`include/hdr_histogram/hdr_histogram.hpp`，命名空间为 `hdrhist`。

### 核心能力

- 构造参数 `lowest_discernible_value`（2 的幂）、
  `highest_trackable_value`、`significant_digits`（1..5）。
- 子桶数取不小于 `2 * 10^d` 的最小 2 的幂，配合 `unit_magnitude`、
  半数掩码与可移植的常数时间 `clz64`，把任意采样值 O(1) 映射到线性
  `uint64_t` 计数数组；全量程桶内相对误差不超过 `10^-d`。
- 计数与总数均为饱和 64 位加法，溢出时置位 `has_overflown()` 并保持
  `UINT64_MAX`，不会回绕。
- `record_corrected_value(value, expected_interval)` 按
  `expected_interval` 递减步长补录停顿期间被遗漏的排队样本，修正协调
  遗漏导致的尾延迟低估。
- 同构直方图按索引无损相加；异构/跨精度直方图以源桶上界回填，得到
  无损上界合并；差值计算对欠载计数钳零并返回欠载量。
- `p50/p90/p99/p999/p9999` 分位数、最小/最大值、均值与总体标准差。
- 快照采用 LEB128（含 ZigZag 有符号编码工具）加零游程 RLE，前置
  CRC32 与长度字段；解码对截断、长度不符、CRC 错误、魔数/版本错误、
  越界游程、尾随字节一律抛出 `SnapshotError`。

### 示例

```cpp
#include "hdr_histogram/hdr_histogram.hpp"

hdrhist::HdrHistogram histogram(1, 3'600'000'000ULL, 3);
histogram.record_value(142);
histogram.record_corrected_value(50'000, 100);  // 补偿停顿

auto p99 = histogram.p99();
auto wire = hdrhist::encode_snapshot(histogram);
auto restored = hdrhist::decode_snapshot(wire.data(), wire.size());
```

### 构建与测试

```sh
cmake -S . -B build
cmake --build build
ctest --test-dir build --output-on-failure
```

测试覆盖量程边界映射与桶连续性、2 万随机样本的相对误差界、协调遗漏
补偿前后的尾延迟差异、同构与跨精度合并守恒、饱和计数，以及每个截断点
和 CRC/魔数/尾随字节损坏的坏包拒收。
