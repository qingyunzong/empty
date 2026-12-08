# snapline — 快照血缘、引用保护与崩溃对账包

`prescreen.local/ps-a8c0299b87/snapline` 是一个可直接导入的 Go 包，为支持时间点
只读克隆快照的本地存储引擎提供：

- **快照血缘依赖图**（`Graph`）：根快照与克隆组成的父子链，每个快照保存扁平化的
  完整段清单（含继承自祖先链的所有基础段），并保留已释放顶点以便审计完整血缘。
- **引用保护**：每个数据段按存活快照清单维护引用计数与引用者集合；只要任意存活
  克隆（直接或经祖先链）引用该段，它就处于受保护状态，删除操作被拒绝。
- **显式 Pin**：`NewSegment`/`AttachSegment` 返回的在写段自动加 Pin，后台 GC 绝不
  回收未密封进任何快照的在途段；Pin 为引用计数，须与 `Unpin` 配对。
- **级联回收**：`Release` 释放快照时沿“已死祖先链”一次性结算引用，最后一个引用
  消失的段在同一把锁内完成保护复核与物理删除，克隆释放即自动触发整链回收。
- **崩溃后孤儿段清扫对账**：`Open` 扫描 `segments/` 与 `snapshots/`，重附磁盘上的
  快照清单、清扫无主段与原子写残留的 `*.tmp`、报告缺失段与损坏清单，支持仅报告
  模式（`WithReconcileReportOnly`）与显式 `Reconcile(sweep)`。
- **后台清扫器**：`WithReaper(interval)` 启动周期性 GC，`Close` 优雅停止。

## 磁盘布局与崩溃安全性

```
<root>/
  segments/<segment-id>.seg    不可变数据段文件
  snapshots/<snapshot-id>.json 原子写入的快照清单
```

- 清单与段删除均采用“写临时文件 → fsync → 原子 rename → 目录 fsync”，崩溃最多
  留下 `*.tmp` 残文件，绝不会产生半写的已提交元数据。
- `CreateSnapshot` 先持久化清单再更新内存图；`Release` 先更新内存图再删除清单，
  两种顺序都保证重启对账后状态收敛，不会复活已销毁快照或丢失存活快照。
- 所有结构性操作由同一把互斥锁串行化，使“保护检查”与“物理 unlink”相对快照创建
  原子化，并发克隆与并发 GC 之间不存在可误删的时间窗。

## 快速上手

```go
m, _ := snapline.Open("/var/lib/engine")
defer m.Close()

id, path, _ := m.NewSegment()      // 创建段并自动 Pin
os.WriteFile(path, payload, 0o644)
m.CreateSnapshot("root", "", []snapline.SegmentID{id})
m.Unpin(id)                        // 密封后由快照引用接管保护

m.CreateSnapshot("clone", "root", []snapline.SegmentID{id})
m.Release("root")                  // 不删任何段：clone 仍引用 id
gc, _ := m.Release("clone")        // 级联回收 id 的段文件
```

## 验证

```sh
go test ./...                 # 功能、对账、崩溃恢复测试
go test ./... -race -count=5  # 并发创建/克隆/销毁/GC 压测与竞态检测
```

压测（`TestStressConcurrentCreateCloneDestroyGC`）中多 worker 并发创建根快照、
克隆、随机销毁与 GC，并在每次销毁后断言：所有仍存活快照清单中的段在磁盘上存在
且图中处于受保护状态；最终排空后断言无段文件、无图节点、无 Pin 泄漏，实现零误删。
