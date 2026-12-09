# PS Check Pipeline

面向写密集引擎的 Go 1.22 可导入组件，把大载荷校验从主写临界区移到无锁检验流水线，同时用 WAL 帧边界和重启修复保证崩溃后仍能重建完整校验边界。

## 组件

- `checkpipe`：基于单调序号环的 MPMC 无锁有界队列、带 `context` 的 `Channel[T]`，以及多 worker `Pipeline`。数据路径只使用原子 CAS；唤醒 channel 仅作调度提示，关闭时通过独立广播 channel 唤醒所有等待者。
- `walbacklog`：WAL 积压削峰节流控制器。使用加权令牌桶、原子积压记账和 AIMD/线性调压：积压超过目标后降低速率，达到硬上限降到下限，回落后逐步恢复。
- `recovery`：WAL 帧编解码、顺序扫描、撕裂尾截断、完整边界校验，以及半批确定性重建。修复包会从已持久化数据帧重新计算 CRC64，并追加带 `Repaired` 标志的终端边界。
- `writeflow`：端到端编排包，串联节流准入、WAL 数据帧、检验流水线、按批收集校验结果和边界提交。`cmd/psbench` 是高压复现命令。

## 崩溃一致性协议

1. 主写路径先经 `walbacklog.Controller.Acquire` 获取令牌，再向 WAL 追加 `FrameData`。数据帧携带 `BatchID`、批内 `Seq`、载荷长度和头部 CRC；此时不计算大载荷校验和。
2. 数据帧写入后才向 `checkpipe.Pipeline` 提交检验任务。编排层默认让 checker 按 `PayloadOffset` 从 WAL 读回载荷，避免调用方复用缓冲区造成数据竞争，也保证校验对象就是已落盘字节。
3. 同一批的所有结果到齐且批次封闭后，校验提交器排序条目、计算聚合值并追加 `FrameBoundary`；边界包含每条记录的 `Seq` 与 CRC64，随后可按配置 `Sync`。
4. 重启时 `recovery.Scan` 顺序解析 WAL：
   - 有匹配终端边界且逐条校验通过：批次完整。
   - 只有数据帧、没有终端边界：半批；`recovery.Repair` 重算全部载荷并追加修复边界。
   - 末尾头部/载荷撕裂：截断到最后一个完整帧偏移，再修复前面的半批。
   - 已提交边界与载荷校验不一致：返回 `recovery.ErrChecksumMismatch`，不静默覆盖历史边界。

因此，进程崩溃或尾帧撕裂不会丢失“完整校验边界”：所有已确认写入的数据帧都在 WAL 中，边界可由修复包确定性重建。严格掉电场景应在事务确认前 `Sync` 数据帧，或使用组提交；`writeflow.Config.SyncBoundary` 控制边界同步，`recovery.Writer.Sync` 可用于数据/边界持久化策略。

## 导入示例

```go
import (
    "context"

    "prescreen.local/ps-da32f4c3eb/checkpipe"
    "prescreen.local/ps-da32f4c3eb/recovery"
    "prescreen.local/ps-da32f4c3eb/walbacklog"
    "prescreen.local/ps-da32f4c3eb/writeflow"
)

func example() error {
    throttle, err := walbacklog.New(walbacklog.DefaultConfig())
    if err != nil { return err }
    if err := throttle.Acquire(context.Background(), 256); err != nil { return err }
    throttle.AddBacklog(256)
    defer throttle.ReleaseBacklog(256)

    pipeline := checkpipe.New(checkpipe.Config{Workers: 4, Capacity: 4096})
    future, err := pipeline.Submit(context.Background(), checkpipe.Request{
        BatchID: 1, Seq: 0, Payload: make([]byte, 4096),
    })
    if err != nil { return err }
    result, err := future.Wait(context.Background())
    if err != nil { return err }
    _ = result.Checksum

    report, err := recovery.Scan("/var/lib/engine/wal.log")
    if err != nil { return err }
    _, err = recovery.Repair(context.Background(), recovery.DefaultConfig(report.Path))
    return err
}
```

完整引擎可直接使用 `writeflow.New(writeflow.DefaultConfig(path))`，并发调用 `Engine.Write`，最后调用 `Engine.Close`；测试 `writeflow.TestEngineConcurrentWriteAndCrashRepair` 覆盖 8 生产者、800 条写入、50 个批量边界、重启半批修复和复验。

## 验证

```bash
gofmt -w .
go vet ./...
go test ./... -count=1
go test -race ./... -count=1
./scripts/verify.sh
go run ./cmd/psbench -writes 120000 -producers 8 -payload 256
```

本环境最近一次实测：

- `checkpipe.TestHighPressurePipelineThroughput`：120,000 个 256B 任务、8 生产者、8 checker，主路径提交约 `1,415,362 jobs/s`，校验约 `1,624,597 jobs/s`，零错误、零校验不一致。
- `writeflow.TestEngineHighPressureSteadyThroughput`：64,000 个 256B 写入、8 生产者，主写路径约 `41,653 writes/s`，关闭后排空且 `recovery.Verify` 通过，积压归零。
- `go test -race ./... -count=1`：四个包全部通过；高压、并发 MPMC、令牌桶、撕裂尾、半批修复和载荷损坏检测均包含在测试中。
- `cmd/psbench -writes 120000`：约 `40,452 writes/s`，`wal_verify=OK`，模拟半批修复 `post_verify=OK`。

## 包索引

- `checkpipe/queue.go`：序号环 MPMC 无锁队列。
- `checkpipe/channel.go`：上下文阻塞通道与关闭广播。
- `checkpipe/pipeline.go`：校验 worker、Future、结果回调和可选 WAL 载荷加载器。
- `walbacklog/controller.go`：令牌桶、积压调节和统计。
- `recovery/format.go`：帧头、条目编码和 CRC64 聚合。
- `recovery/wal.go`：WAL Writer 与顺序扫描器。
- `recovery/repair.go`：半批修复、撕裂截断和一致性校验。
- `writeflow/engine.go`：生产写路径编排与批次提交。
