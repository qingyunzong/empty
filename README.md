持续性能剖析后端按时间片汇聚成百上千台实例的 CPU 采样堆栈并自动识别版本发布引起的性能回归时，仅靠扁平函数耗时差值既会丢弃内联调用层级，又容易被单机短时毛刺误导而频繁误报。本仓库用纯 C++17、零第三方依赖实现一套剖析树合并与统计学回归分析模块，编译为静态库供剖析聚合服务直接链接。

## 模块组成

- `include/profmerge/folded_stack.hpp` — 折叠栈解析与规范前缀树
- `include/profmerge/variance.hpp` — Welford 在线矩与 Chan 并行方差合并
- `include/profmerge/statistics.hpp` — 正则化不完全 Beta、Welch 检验、BH 校正
- `include/profmerge/profile_pipeline.hpp` — 快照归一化到回归清单的串联入口

## 设计要点

### 1. 前缀树合并与递归处理

- 文本格式每行一条样本：`frame[;frame...] [weight]`，帧内用 `|` 区分内联帧与物理帧，实体可带 `[file:line]`，`;`、`|`、`\` 用反斜杠转义。
- 每个栈位置是独立结构节点（出现位置前缀树），对所有非递归节点严格满足
  `inclusive_weight == self_weight + Σ(非递归子节点 inclusive_weight)`；
  全局非递归自时间之和恒等于根节点总样本权重，由 `checkInvariants()` 校验。
- 同一帧键在根到节点路径上再次出现即判定为递归重入（直接递归 `A;A;A` 与互递归 `A;B;A` 共用一套机制），节点打 `recursive_occurrence` 标记并累计 `recursive_weight`。
- 函数级聚合 `aggregateByFunction()` 只计入每个函数的首次出现节点，递归重入叶子的自时间按物理叶子函数重定向，保证单条样本不会在递归祖先上重复累加总耗时。
- 两种内联视图：`InlineView::Expanded` 把内联帧展开为真实树层级；`InlineView::Collapsed` 将内联帧归并进物理帧。两种视图根总样本权重完全一致。

### 2. 数值稳定方差

- `PartialMoments` 维护 Welford 的 `mean` 与 `M2`，`combine()` 实现 Chan/Golub/LeVeque 并行合并公式，全程 `long double` 累加。
- `SnapshotNormalizer` 把每份快照权重归一化为占比（缺失键按真实 0 计入），按 key 输出均值与 Bessel 无偏样本方差。
- 1e9 大偏移量、小抖动场景下仍能恢复正确方差，避免朴素平方和的灾难性抵消。

### 3. 显著性与多重检验

- `regularizedBeta()` 用 Lentz 连分式配合 `x < (a+1)/(a+b+2)` 的对称变换求正则化不完全 Beta；Student t 分布经 `I_{ν/(ν+t²)}(ν/2, 1/2)` 给出双侧/单侧 p 值。
- `welchTest()` 计算异方差 Welch t 与 Welch–Satterthwaite 有效自由度；当两组方差均为 0 时走确定性边界：均值不同则命中方向 p=0、否则 p=1，并置 `deterministic=true`。
- `benjaminiHochberg()` 实现 BH 阶进拒绝与单调化调整 p 值；`analyzeRegressions()` 叠加最小样本支撑度、最小绝对/相对效应量阈值，输出按调整 p 值排序的回归清单。

## 构建与测试

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
ctest --test-dir build --output-on-failure
```

开启 `-Wall -Wextra -Wpedantic -Wshadow -Wconversion -Wsign-conversion`，当前零告警；19 个用例覆盖递归权重守恒、内联视图总量不变、转义解析、Chan 方差对高精度两遍参考解、大偏移稳定性、Beta/t 分布已知值、BH 阶进、零方差边界以及漂移/纯噪声端到端区分。

## 最小用法

```cpp
#include "profmerge/profile_pipeline.hpp"
using namespace profmerge;

std::vector<SnapshotInput> baseline;   // 每机一份快照 WeightMap
std::vector<SnapshotInput> experiment; // 发布后快照

RegressionConfig cfg;
cfg.min_samples_per_group = 5;
cfg.min_absolute_effect = 0.01;
cfg.min_relative_effect = 0.10;
cfg.fdr_q = 0.05;
cfg.alternative = Alternative::Greater;

for (const RegressionFinding& f :
     runRegressionAnalysis(baseline, experiment, cfg)) {
    if (f.significant) {
        // f.key, f.test.effect, f.test.p_value, f.adjusted_p_value
    }
}
```
