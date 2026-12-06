# swiftring

仅使用 Go 标准库实现的 OpenStack Swift Ring 风格分布式对象存储控制面包：
四级故障域拓扑加权分配、整数/小数副本、`min_part_hours` 冷却锁增量重平衡、
Overload/Dispersion 评估，以及确定性 Handoff 备用节点迭代器。

导入路径（模块 `prescreen.local/ps-0d8d07675f`）：

```go
import "prescreen.local/ps-0d8d07675f/swiftring"
```

## 快速开始

```go
clock := swiftring.NewFakeClock(time.Now()) // 测试中可注入可控时钟
b, _ := swiftring.NewBuilder(12, 3, time.Hour, swiftring.WithClock(clock.Clock()))

// Region / Zone / Server / Device 四级拓扑，weight 为磁盘容量权重
b.AddDevice("r1", "z1", "s1", "d1", 100)
// ...

ring, report, err := b.Rebalance() // 首次为初始建环，之后为冷却门控的增量 rebalance
_ = report

nodes := ring.GetNodes(0)                 // 分区 0 的主副本（矩阵行序，确定性）
for it := ring.GetMoreNodes(0); it.Next(); { // 确定性 Handoff 全链（跳过主副本）
    backup := it.Current()
    _ = backup
}

health := ring.Health() // Overload + Dispersion 报告
audit := b.AuditCooldown() // 重放迁移日志，校验冷却锁零违规
```

## 核心语义

- **分区矩阵**：`Ring.Replica2Part2DevID()` 返回深拷贝的
  `replica2part2dev_id[replica][partition]`；`2^partPower` 个分区。
- **整数/小数副本**：`R=3` 为 3 行全满；`R=2.5` 时前 2 行全满，第 3 行按
  确定性哈希均衡选取 `round(0.5*P)` 个分区填充，全局槽位数精确逼近 `P*R`。
- **权重比例分配**：目标槽位数 `target[d] = S * weight[d] / Σweight`，
  贪心 + 单槽局部搜索 + 全量重建候选择优共同逼近配额；`BalanceReport.MaxOverload`
  为设备相对目标的最大正偏差。
- **四级分散**：同一分区内禁止设备重复；代价函数按
  Region < Zone < Server < Device 的冲突深度施加递增惩罚，可行时实现 0 冲突，
  `R > Region 数` 时优先把同 Region 的额外副本分散到不同 Zone/Server。
- **冷却锁**：每个分区记录 `lastMove` 时间戳。单次 `Rebalance` 只迁移
  冷却已过（`now-last >= minPartHours`）或当前引用了**已彻底移除设备**的分区；
  每个分区每轮最多迁移一次。`MoveLog()` 与 `AuditCooldown()` 可独立审计。
- **最小搬迁与收敛**：局部搜索以“拓扑冲突 >> 配额偏差 >> 变更槽数”为代价
  优先级，迁移代价抑制无谓抖动；全部分区可移动时追加一次全量贪心重建候选，
  按全局目标函数择优以跳出单槽局部最优。多轮推进时钟后 Overload/冲突收敛到接近 0。
- **Handoff**：`GetMoreNodes(p, opts...)` 返回确定性哈希序迭代器，默认枚举全部
  存活设备且跳过主副本、无重复；`HandoffConflictFree(level)` 额外跳过与已选节点
  同故障域（及更深层）的设备；`HandoffLimit(n)` 限制数量。

## 测试

```bash
go test ./swiftring/... -count=1
go test -race ./swiftring/...
```

测试覆盖：整数/小数副本的权重精确分配与零冲突、多 Region/Zone 扩容（新增高容量
Region）与缩容（整 Zone 移除）时间线中的冷却零违规与多轮收敛、权重归零排空、
Handoff 全链无重复且覆盖全部存活设备（含排空设备）、冲突域过滤、
`R=5/3 Region` 的层级分散下限，以及相同历史的矩阵/顺序确定性。
