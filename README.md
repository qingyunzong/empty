高吞吐网络流量监控与数据库热点键检测引擎需要在固定极小内存内实时识别海量数据流中的重度访问者（Heavy Hitters / Top-K 热点键），同时支持多节点分片无损合并以及按时间窗口自动淘汰过期历史热点。请基于 Go 标准库实现一个可嵌入流式分析与缓存热键检测系统的保守更新 Count-Min Sketch 与 Space-Saving 滑动窗口 Top-K 估计包。核心机制包括：1）支持标准 Count-Min Sketch 与保守更新模式（Conservative Update：插入权重 `c` 时仅把当前 `d` 行哈希槽中低于 `min_val + c` 的计数器抬升至 `min_val + c`，在不破坏无低估不变式 `est(x) >= true(x)` 的前提下显著压低哈希碰撞高估误差），并支持 `Count-Mean-Min` 无偏降噪查询与多实例跨节点精确合并；2）Space-Saving 确定性有界 Top-K 追踪器（基于 O(1) 频次桶双向链表 Stream-Summary 结构）：维护最多 `K` 个热点项的精确估计频次 `count` 与最大高估误差上界 `error`，能明确区分“保证为真 Heavy Hitter（`count - error > threshold`）”与“候选可能热点”，严禁使用全表排序替代 O(1) 频次桶迁移；3）时间滑动窗口聚合（Sliding Window Sub-Sketches）：将大窗口切分为 `W` 个定长环形子桶，窗口推进时精准淘汰最老子桶并按子桶精确/插值聚合当前活跃窗口内的热点频次与全局 Top-K，支持任意高倾斜 Zipf 分布与热点突发迁移快速响应。测试须验证无低估不变式、保守更新显著优于标准 Count-Min Sketch 的相对误差、Stream-Summary O(1) 桶链表结构完整性、分布式合并精度以及热点切换后滑动窗口快速淘汰旧热点。

---

# `hotkey`：保守更新 Count-Min + Space-Saving 滑动窗口 Top-K

仅依赖 Go 标准库的可嵌入流式热点检测包，包名 `hotkey`（模块根目录）。所有结构内存固定、更新路径无排序、热路径零分配（基准见下），单 goroutine 使用；多节点部署时各节点独立构建 sketch，再用 `Merge` 做计数器级无损合并。

## 文件布局

- `cms.go`：`CountMinSketch`（标准 / 保守更新两种模式）、`Estimate` 无低估查询、`CountMeanMin` 降噪查询、`Merge` 精确合并、`Clone` / `Reset` / `MemoryBytes`。
- `space_saving.go`：`SpaceSaving` + Stream-Summary（`items` 键映射、`groups` 频次映射、频次桶双向有序链表、桶内双向链表），`HotItem{Key, Count, Error, Lower}` 与保证/候选分类。
- `window.go`：`SlidingWindow`，`W` 个定长环形子桶（每个子桶内置一个 CMS 与一个 Space-Saving），按时间网格 `q = floor(t/step)` 定槽，槽位复用即精准淘汰最老子桶；提供精确合并聚合与可选的最新子桶速率外推（插值）。
- `*_test.go` / `example_test.go` / `bench_test.go`：不变式、误差对比、链表结构完整性、合并、窗口淘汰、差分参考、可运行示例与基准。

## 快速使用

```go
import "prescreen.local/ps-1903ade750" // 包名 hotkey

// 1) 保守更新 Count-Min：Estimate 永远是真实频次的上界
cms := hotkey.NewConservativeCountMinSketch(4, 1<<14) // d=4 行, w=16384 列
cms.UpdateN("ip:10.0.0.1", 1)
_ = cms.Estimate("ip:10.0.0.1")       // min_d 计数器，满足 >= true(x)
_ = cms.CountMeanMin("ip:10.0.0.1")    // Count-Mean-Min 降噪浮点估计

// 2) 多节点分片：同 d/w、同一固定 FNV 双哈希族，逐格相加即无损合并
nodeA := hotkey.NewConservativeCountMinSketch(4, 1<<14)
nodeB := hotkey.NewConservativeCountMinSketch(4, 1<<14)
merged := hotkey.NewConservativeCountMinSketch(4, 1<<14)
_ = merged.Merge(nodeA)
_ = merged.Merge(nodeB) // 维度不一致返回 hotkey.ErrDimensionMismatch

// 3) Space-Saving Stream-Summary：最多 K 个桶，更新为 O(1) 指针迁移
ss := hotkey.NewSpaceSaving(1024)
ss.Update("cache-key-007")
for _, h := range ss.GuaranteedHeavyHitters(1000) { // h.Lower = h.Count-h.Error > 1000
    _ = h.Key
}
for _, c := range ss.CandidateHeavyHitters(1000) {    // Count>1000 但 Lower<=1000
    _ = c.Key
}
_ = ss.TopK(20) // 仅在报表时对 <=K 个条目排序

// 4) 时间滑动窗口：10 分钟窗口切成 8 个 75s 环形子桶
win := hotkey.NewSlidingWindow(hotkey.WindowConfig{
    WindowDuration: 10 * time.Minute,
    SubBuckets:     8,
    TopKCapacity:   256,
    CMSDepth:       4,
    CMSWidth:       1 << 16,
    Conservative:   true,
})
win.ObserveAt("flow-tuple", 1, time.Now())
top := win.TopK(20)                       // 融合合并 CMS 上界 + SS 认证下界
guaranteed := win.GuaranteedHeavyHitters(10000)
_ = win.TopKInterpolated(20, time.Now())  // 对当前未满子桶做 step/elapsed 外推
```

## 关键不变式与算法要点

- **CMS 无低估**：标准更新每行槽 `+= c`；保守更新先取路径 `d` 个槽的最小值 `m`，仅把 `< m+c` 的槽抬到 `m+c`。归纳可得每个路径槽始终 `>= true(x)`，故 `Estimate = min` 为合法上界；CU 的每个计数器还逐格不超过同流标准 CMS（`TestConservative_CellwiseDominance`）。
- **Count-Mean-Min**：每行减去 `(rowSum_i - C[i,h_i(x)])/(w-1)` 的估计碰撞噪声，取 `d` 个残差中位数，再与经典 CM min 取 `min`（Deng & Rafiei 2007 的标准 CMM 收尾），用于降低高估；它是无偏降噪近似，不受无低估保证约束。
- **合并**：标准模式下分片 sketch 逐格相加与单实例喂入并集流完全一致（测试用 `reflect.DeepEqual` 比对计数器）；CU 分片合并后仍满足无低估，且合并 CU 的查询值不超过同参数标准 sketch。
- **Space-Saving 边界**：被监控项满足 `Count-Error <= true <= Count`。淘汰最小频次组的队首桶时，新项 `Count = minFreq + w`、`Error = minFreq`，认证下界恰为 `w`。频次组按频次有序双向链表 + `freq -> group` 映射，迁移只做常量指针操作；`TopK` 排序只发生在查询期的至多 `K` 个条目上。
- **滑动窗口聚合**：活跃区间为 `[q-W+1, q]`；频次查询把活跃子桶 CMS 按行合并后取 min（等价于合并后的 CMS，而非各桶 min 之和）；全局 Top-K 的 `Count` 取融合 CMS 上界，`Lower` 取各子桶 SS 的 `Count-Error` 之和，因此窗口级仍有 `Count-Error > threshold` 的保证分类。

## 测试与验证

```bash
go test ./... -count=1          # 全部测试
go test ./... -race             # 竞态检测（本环境通过）
go vet ./...                    # 静态检查
go test ./... -bench 'Benchmark' -benchtime=300ms
```

测试与需求逐条对应（确定性种子，可重复）：

- 无低估不变式：`TestCMS_NoUnderestimate`（两种模式、加权 Zipf、`d=5,w=256` 高碰撞）、`TestCMS_ConservativeMerge`、窗口结果边界断言。
- CU 显著更优：`TestConservative_AccuracyAdvantage`——同流同参数下，true>=50 的键平均相对误差标准 `1.946` vs 保守 `0.754`（约 0.39×），质量加权 L1 `1.721` vs `0.608`；断言 CU 均值误差低于标准的 70%。
- CMM 降噪：`TestCountMeanMin_Denoise`——Top20 平均相对误差 CM-min `0.268` vs CMM `0.117`，且 CMM 结果恒不超过 CM min。
- Stream-Summary 结构完整性：`TestSpaceSaving_StreamSummaryStructure` 内的 `checkStreamSummaryInvariants` 校验环、双向链接、排序、`groups/items` 映射一致性、头尾最小性、桶计数与组频一致，以及全部被监控项的 `Lower <= true <= Count`；`TestSpaceSaving_AgainstNaiveReference` 与教科书线性扫描参考做差分。
- 分布式合并精度：`TestCMS_MergeExact`（4 节点分片，合并计数器与单体参考 `DeepEqual`，并校验维度错误与 Clone 独立性）、`TestCMS_ConservativeMerge`。
- 窗口淘汰与迁移：`TestSlidingWindow_EvictsOldHotspot`（W=4，旧热点只在 q0；推进到 q4 槽位复用后旧热点 CMS 残留为 `0`、Top1 切换为新热点且其计数精确为 `56000`）、`TestSlidingWindow_PreciseRingRotation`（W=2 单步精准淘汰 + `Advance` 跳变清理）、`TestSlidingWindow_ZipfGlobalTopK`（真 Zipf-rank 流 10/10 召回且融合边界成立）、`TestSlidingWindow_Interpolation`。

本环境（Go 1.27、amd64、容器内单核微基准，键预生成、0 分配）参考吞吐：CMS 标准更新约 `31 ns/op`，CU 约 `56 ns/op`，Space-Saving 更新约 `105 ns/op`，窗口 Observe（CU CMS + SS）约 `112 ns/op`。`go test -cover` 语句覆盖率约 96%。
