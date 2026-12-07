分布式实时流处理引擎在亿级基数键空间上统计高频热点项（Heavy Hitters）时，精确哈希计数表会瞬间撑爆节点内存；而简单丢弃长尾键或采用非可合并本地 Top-K 汇总，在多分区归并及滑动时间窗口过期淘汰场景下会丧失任何数学误差保证。请为流式聚合引擎编写一套可嵌入的 C++17 可合并 Misra-Gries 频次摘要与确定性滑动窗口热点追踪组件，不依赖第三方库。核心设计要求如下：1）实现单流 Misra-Gries 摘要结构（容量参数 `k`）：支持带正权重更新（Weighted Stream）的 `O(1)` 均摊或堆辅助批量扣减机制（记录全局累积扣减量 `decrement_total`），严格保证任意键 `x` 的估计频次 `f_hat(x)` 满足 `f(x) - N/(k+1) <= f_hat(x) <= f(x)`（`N` 为流总权重）；2）实现严格保持误差界的可合并规约算子（Mergeable Summary）：给定两个容量为 `k` 的分区摘要 `S1`、`S2`，先按相同键求和合并计数表，再若条目数超过 `k` 则取第 `k+1` 大计数值 `c_{k+1}` 从全部条目中统一扣除并剔除非正条目，同时更新合并后总权重与误差上界，确保任意深度二叉树并发归并后的误差界仍严格成立；3）实现基于指数直方图（Exponential Histogram）或时间分桶环的滑动窗口包装器：支持按时间跨度 `W` 过期旧桶并动态合并存活桶摘要，同时返回每个候选热点的精确 `[f_min, f_max]` 频次置信区间。通过 Zipf 偏斜流、对抗性均匀噪音流与 8 分区树形并发合并测试，断言所有真实高频键无一漏检，且每个键的真实频次 100% 落入输出误差区间内。

## 组件

- `include/heavyhitters/misra_gries.h`：头文件版加权 Misra-Gries 摘要。
- `include/heavyhitters/sliding_window.h`：事件时间分桶环、过期淘汰、桶摘要合并与确定性频次区间。
- `tests/`：Zipf、对抗性均匀噪音、加权更新、8 分区并发树形合并、滑动窗口召回与区间测试。

## 数学保证

对容量为 `k`、总权重为 `N` 的摘要，组件维护全局累计扣减量 `decrement_total = D`，并保持：

```text
D <= N / (k + 1)
f_hat(x) <= f(x) <= f_hat(x) + D
```

因此整数权重下严格满足：

```text
f(x) - N / (k + 1) <= f_hat(x) <= f(x)
```

加权更新在条目数超过 `k` 时，用最小堆取得当前最小有效计数并批量扣减，避免逐键扫描。合并两个同容量摘要时，先求和有效计数；若超过 `k` 个条目，则以第 `k+1` 大计数为统一扣减量，并将该扣减量累加进 `D`。每个中间摘要都维持同一不变量，因此任意深度二叉树归并后仍满足误差界。

滑动窗口按固定桶宽保存仍可能属于窗口的桶。查询时将完全位于窗口内的桶和可能部分过期的边界桶分开合并：

```text
f_min(x) = f_hat_fully_included(x)
f_max(x) = f_hat_included(x) + D_included
```

边界桶中可能已经过期的权重只增加上界，不计入下界，因此区间是确定性保证，不依赖随机采样。

## 快速使用

```cpp
#include "heavyhitters/misra_gries.h"
#include "heavyhitters/sliding_window.h"

heavyhitters::MisraGriesSummary<int> summary(128);
summary.update(42, 3);
auto merged = heavyhitters::MisraGriesSummary<int>::merge(left, right);

heavyhitters::TimeBucketRingWindow<int> window(128, /*W=*/60000, /*bucket=*/1000);
window.insert(event_time, key, weight);
auto snapshot = window.snapshot(now);
auto bounds = snapshot.bounds_for(key);
auto hotspots = snapshot.heavy_hitters(threshold);
```

## 复杂度

- 加权更新：均摊 `O(log k)`，空间 `O(k)`。
- 两摘要合并：有效条目求和 `O(k log k)`，第 `k+1` 大选择为平均 `O(k)`。
- 窗口过期：每个桶只入队和出队一次；快照合并当前存活桶。
- 热点召回：真实频次 `f(x) >= threshold` 的键一定满足 `f_hat(x) + D >= threshold`，不会漏检。

## 构建和测试

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
ctest --test-dir build --output-on-failure
```
