# shardtx：单机跨分片复合更新的死锁免疫与原子提交包

本模块（`module prescreen.local/ps-db91cd2230`，仅依赖 Go 标准库）针对题目中的两个真实故障：

1. **锁升级环死锁**：两个协程各持有一个分片的共享锁，随后分别申请对方分片的排他锁（共享→排他升级），在等候图（WFG）上形成环，双方永久等待。
2. **2PC 中途崩溃**：预写二阶段提交写入中途进程崩溃，导致部分分片已改、部分未改；重启后必须把“已提交”的分支全部重做、把“未决 prepared”分支清扫回滚。

模块提供可直接导入的包，并附带高频冲突压测、崩溃恢复测试与 `-race` 竞态验证。

## 包结构

| 包 | 职责 |
| --- | --- |
| `wfg` | 通用有向等候图与 DFS 环检测（确定性输出一个闭合环） |
| `lock` | 死锁感知的分片锁管理器：共享/排他/就地升级、FIFO 队列、注册即检环、受害者即时抢占、统计与事件 |
| `wal` | 长度帧 + CRC32 的追加式预写日志：每条记录 `Write` 全量写并 `fsync`，重放容忍撕裂尾帧 |
| `twopc` | 本地二阶段提交协调器：每分支 `Prepare` 记录、`Commit/Abort` 决策、重启重放与未决分支清扫（幂等） |
| `engine` | 跨分片复合更新引擎：读共享锁 → 校验 → 升级排他 → 2PC → 提交后应用 → 释放锁，内置死锁重试与重启重建 |
| `cmd/stressdemo` | 可运行的端到端演示与公开 API 冒烟程序 |

## 死锁检测与即时抢占

每次锁等待注册时，`lock.Manager` 在同一把互斥锁下构建当前 WFG 并立即跑环检测。边包含两类真实等待依赖：

- **持锁冲突边** `T -> H`：请求模式与 H 持有的锁冲突（升级时跳过事务自身的共享持有）；
- **FIFO 队头依赖边** `等待者 -> 队头等待者`：严格 FIFO 的队头阻塞会卡住“与当前持有者兼容”的请求（例如排在排他等待者后面的共享请求），仅看持锁边会漏掉这类环。

发现环后按策略选择受害者（默认 `VictimLeastWork`：持锁分片最少、回滚代价最小，平局取最年轻；另有 `Youngest/Oldest/Random`），立即把受害者的等待请求以 `*lock.DeadlockError`（`errors.Is(err, lock.ErrDeadlock)` 为真，携带 `Cycle` 与 `Victim`）唤醒，并从队列移除。检测器在一次注册内循环剥离全部当前环。受害者事务层负责回滚：引擎在任意锁错误路径调用 `ReleaseAll` 释放全部锁；裸用 `lock` 包时由调用方在收到 `ErrDeadlock` 后执行 `ReleaseAll`（与测试/演示一致）。受害者释放锁后 `pump` 唤醒队首，环被打破，无需超时。

```go
mgr := lock.NewManager(lock.WithVictimPolicy(lock.VictimLeastWork))
err := mgr.AcquireExclusive(ctx, lock.TxnID("txn-1"), lock.ShardID("shard-0"))
if errors.Is(err, lock.ErrDeadlock) {
    mgr.ReleaseAll(lock.TxnID("txn-1")) // 回滚：释放本事务全部锁
    // 用新事务 id 重试
}
```

确定性回归测试 `lock/queue_cycle_test.go` 精确复现了“持锁边 + 队头边”的三环场景；`lock/manager_test.go` 复现题目中的双协程双分片环与同分片升级环（四种受害者策略各跑一遍）。

## 预写 2PC 与重启清扫

协议顺序（提交点是 durable 的 `Commit` 记录）：

1. `Coordinator.Prepare(txn)`：为每个分片分支追加一条 `KindPrepare`（内含前向 `Ops` 与补偿 `Undo`），每条都 fsync；全部分支落盘后进入 `prepared`。
2. `Coordinator.Commit(id)`：追加一条 `KindCommit` 并 fsync。返回成功即原子提交点；此后引擎把变更应用到分片表（进程崩溃也会在重启时由 WAL 重做）。
3. 失败路径 `Coordinator.Abort(id)`：追加 `KindAbort`（对已 abort 幂等，对已 commit 返回 `ErrAlreadyCommitted`）。

重启调用 `Recover` / `RecoverWith(executor)` 重放日志并分类：

- `Committed`：有提交决策，按日志顺序对每个分支执行 `RedoCommit`（引擎据此把种子数据 + 已提交变更重建为一致状态）；
- `Aborted`：已有 abort 决策，丢弃；
- `Swept`：只有 prepare、没有决策的“未决分支”（崩溃窗口）。恢复立即追加一条 durable `Abort` 完成清扫，并通过 `UndoSweep` 回调补偿可能已产生的分支效果。再次恢复时这些事务已是 `Aborted`，清扫幂等。

`twopc/coordinator_test.go` 覆盖：提交重做、仅 prepare 被清扫且二次恢复幂等、部分分支 prepare（崩溃在分支写入中途）、带持久参与者的补偿回滚、显式 abort、commit 后 abort 被拒、空日志。

## 引擎用法

```go
e, _ := engine.Open(dir,
    engine.WithSeed(seed),                 // 分片初始基线数据
    engine.WithWALSync(true),              // 每条 WAL append fsync（默认）
    engine.WithLockPolicy(lock.VictimLeastWork),
)
defer e.Close()

report, err := e.UpdateWithRetry(ctx, engine.Request{Branches: []engine.BranchRequest{
    {Shard: "shard-0", Key: "acct-a", Delta: -100}, // 读阶段先取 S，升级阶段升 X
    {Shard: "shard-1", Key: "acct-b", Delta: +100}, // 分支顺序即加锁顺序，可任意洗牌
}}, 128)
```

`Update` 为单次尝试：读共享锁 → 读值并做非负校验 → 按序升级排他 → 写 prepare → 写 commit → 应用 → 释放；被环检测抢占时返回 `lock.ErrDeadlock` 且已释放全部锁、尚未写决策。`UpdateWithRetry` 对死锁以新事务 id 和微小抖动退避重试，业务错误（如 `engine.ErrInsufficientFunds`）与上下文错误立即返回。

## 运行验证

```bash
make test          # 全部单元 + 高频压测（默认规模 race 友好）
make race          # go test -race ./...（含高频压测），零 DATA RACE
make demo          # go run ./cmd/stressdemo
make stress-lock       # 32 协程 x 120 轮 = 3840 个随机多分片事务
make stress-lock-race  # race 下 24 x 80 = 1920 事务
make stress-engine     # 32 x 100 = 3200 笔跨分片转账 + 重启逐字节比对
```

也可用环境变量调整压测规模：`LOCK_STRESS_GOROUTINES`、`LOCK_STRESS_ITERATIONS`、`LOCK_STRESS_TIMEOUT`、`ENGINE_STRESS_GOROUTINES`、`ENGINE_STRESS_ITERATIONS`。

本环境（Go 1.27.1 / linux-amd64 / 16 CPU）实测：

- `go test -race ./... -count=1`：`wfg/wal/twopc/lock/engine` 全部 `ok`，`DATA RACE` 计数为 0。
- `make stress-lock`（32x120）：3840 事务全部完成，检测并剥离 89,180 个环、抢占 89,180 个受害者，结束时 WFG 与持锁表均为空。
- `make stress-lock-race`（24x80，`-race`）：1920 事务全部完成，36,317 个环被即时打破，无竞态报告。
- `make stress-engine`（32x100）：3200 笔转账经 28,667 次死锁抢占重试后全部成功；全局金额守恒、无负余额；关闭后用同一 WAL+种子重开，快照与在线状态 `reflect.DeepEqual` 一致，恢复出的已提交事务数恰为 3200。
- 崩溃恢复测试 `TestCrashRecoverySweepAndRedo` / `TestCrashRecoveryChaosGenerations` 注入“仅 prepare”“commit 后未应用”等崩溃点，多代崩溃-重开后状态始终等于累计已提交结果。
- `go run ./cmd/stressdemo` 四个场景全部通过。

## 设计边界

- 面向**单机**本地引擎：锁与 WFG 为进程内协调，WAL 位于本地目录；不提供跨进程/跨机分布式 2PC。
- 锁为可重入计数的共享锁与排他锁；事务在任意错误路径必须/由引擎保证 `ReleaseAll`。
- 默认每条 WAL 记录 fsync 以保证提交点持久性；`engine.WithWALSync(false)` 与 `wal.WithSync(false)` 仅用于压测提速，持久性由 `wal`/`twopc` 的专项测试覆盖。
- 压测刻意采用比题目场景更密的随机多分片、乱序升级与 FIFO 队列；极端超大规模（如 64x240、2–4 分片）会因中止-重试风暴耗时长，但机制始终推进且不会残留死锁，CI 默认规模与上述 make 目标均在超时内稳定通过。
