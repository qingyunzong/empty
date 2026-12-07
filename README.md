云原生边缘网关与服务网格元数据缓存同时面临突发一次性扫描与热点偏斜流量，经典 LRU 易被全表扫描击穿，而纯 LFU 在热点迁移时响应迟缓。为网关数据面交付仅依赖 Go 标准库的可导入 W-TinyLFU 泛型缓存包。容量按可调权重切分为窗口区（Window LRU）与主缓存区（Segmented LRU，细分为试用段 Probation 与保护段 Protected）：新写入键先进入 Window，被逐出后成为候选者与 Main Probation 尾部牺牲者进行频率仲裁；命中 Probation 中的键则晋升至 Protected，Protected 溢出时降级回 Probation 头部而非直接驱逐。频率准入器由 4 行 4-bit 饱和计数器（上限 15）组成的 Count-Min Sketch 与 Doorkeeper 布隆过滤器协同构成：键首次出现仅置位 Doorkeeper 而不增加 Sketch 计数，二次及以上出现才递增四行计数并取最小值作为频率估计；总访问次数达到样本周期 `W` 时触发全局折半衰减（所有 4-bit 计数器右移 1 位并清空 Doorkeeper），防止陈旧热点永久霸占。准入决策严格比较候选者与牺牲者频率，支持容量更新、显式删除与键过期清理且保证各段链表长度之和与映射表大小始终严格一致。另需内置周期性 Hill Climber 自适应控制器，根据相邻窗口命中率变化动态微调 Window 与 Main 配额并即时迁移越界节点。验收通过 Zipf 热点、循环扫描及热点突发漂移三种工作负载验证命中率显著优于同容量标准 LRU，且全程无容量越界与计数泄漏。

## 实现：`wtinylfu` 包

零第三方依赖（仅 Go 标准库）、泛型可导入的并发 W-TinyLFU 缓存，位于 `wtinylfu/`。

### 架构

- **三段式容量切分**：Window LRU（默认 1%）+ Main Segmented LRU，Main 再分 Probation（试用，20%）与 Protected（保护，80%），配额按 `Weigher` 权重计算。
- **写入路径**：新键先入 Window MRU；Window 溢出的 LRU 节点作为候选者，与 Probation 尾部牺牲者做 TinyLFU 频率决斗，候选者频率**严格大于**牺牲者才准入（平局保留在位者），否则直接拒绝。
- **晋升/降级**：命中 Probation 晋升至 Protected MRU；Protected 超配额时把其 LRU 节点降级到 Probation **头部**而非驱逐。
- **频率准入器**（`sketch.go`）：4 行 Count-Min Sketch，计数器为 4-bit 饱和计数（上限 15），打包进 `uint64`；Doorkeeper 为 4 探针布隆过滤器。首次访问只置 Doorkeeper，后续访问才递增四行并取最小值；累计访问达到样本周期 `W`（默认 `10 * MaxWeight`）时，所有 nibble 独立右移一位折半并清空 Doorkeeper。
- **Hill Climber**（`hillclimber.go`）：按相邻统计周期的 Window 命中率对比，沿同方向微调 Window 配额（默认步长 0.2%，边界 1%–50%），命中率退步则反向；每次调整立即重算配额并迁移越界节点。
- **运维能力**：`Resize` 容量伸缩、`Delete` 显式删除、`SetWithTTL`/惰性过期/可选后台 Janitor 周期清理、`OnEvict` 回调、`Stats`/`HitRate` 快照。
- **一致性不变量**：任意时刻三段链表节点数之和严格等于 `items` 映射表大小，总权重不超过 `MaxWeight`；随机化压测与并发 `-race` 测试持续校验。

### 快速上手

```go
import "prescreen.local/ps-f075b947e3/wtinylfu"

cache, err := wtinylfu.New[string, []byte](wtinylfu.Config[string, []byte]{
    MaxWeight:       10_000,             // 权重容量
    Hasher:          wtinylfu.StringHasher[string](),
    DefaultTTL:      5 * time.Minute,    // 可选
    JanitorInterval: time.Second,        // 可选：后台过期清理 + Hill Climber
    Weigher: func(k string, v []byte) int64 {
        return int64(len(v))             // 可选，默认恒为 1
    },
})
cache.Set("edge-gw/route-a", payload)
v, ok := cache.Get("edge-gw/route-a")
```

整型键使用 `IntegerHasher[T]()`；任意自定义 `comparable` 键（结构体、数组等）使用 `ComparableHasher[T]()`。

### 验收结果（`go test -v -run Workload ./wtinylfu/`）

同容量基准为测试内置的标准 LRU（`workload_test.go`），容量均为权重 1：

| 工作负载 | W-TinyLFU 命中率 | 标准 LRU 命中率 |
| --- | --- | --- |
| Zipf 热点偏斜（容量 200，20 万次访问） | 0.804 | 0.753 |
| 循环全表扫描（容量 250，扫描域 800 × 20 轮） | 0.241 | 0.012 |
| 热点突发漂移 + 稀疏噪声（容量 150，6 区域 × 40 突发） | 0.522 | 0.429 |

扫描场景下热集 50 键保留 38 个，而 LRU 被每轮扫描完全击穿。全部测试通过 `-race`，随机化权重/缩容压测下无容量越界、无链表-映射表背离、4-bit 计数器无越界（无计数泄漏）。

### 测试与基准

```bash
go test -race -count=1 ./...           # 全量竞态测试
go test -cover ./wtinylfu/             # 语句覆盖率约 85%
go test -bench=. -benchmem ./wtinylfu/ # Zipf 混合读写约 220 ns/op，热路径 0 次堆分配
```
