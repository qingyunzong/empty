# 持久化滑动去重 + 零锁组提交屏障 + 重启快速重建索引

针对“本地持久化服务接收上游超时重发写入请求”的 exactly-once 问题，在本
module（`prescreen.local/ps-4f67a2d7ad`，零第三方依赖，Go 1.22+）内提供一组
可导入的 Go 包：

- `dedup`：**持久化滑动去重表**。环形窗口 + map 的 O(1) 去重索引，支持按条数
  与 TTL 滑动淘汰；窗口状态通过 WAL 与原子快照持久化，重启不丢近期请求记忆。
- `wal`：**带 CRC32C 帧的追加日志** + **零锁批量提交刷盘唤醒屏障**
  （`GroupCommit`）。并发请求在通道队列中合并为一个批次，一次 `Write` + 一次
  `fsync`，刷盘后通过关闭 per-request `done` channel 唤醒全部等待者；`Flush`
  是有序持久化屏障。热路径无互斥锁、无 I/O 持锁。
- `engine`：组合上述组件的 **exactly-once 提交引擎**。同 ID 并发请求由
  in-flight flight 合并；`Open` 时先加载原子快照、只重放 WAL 尾部重建索引
  （快照损坏自动回退全量扫描），并在服务前截断撕裂尾帧，实现**重启快速重建**；
  可选 `Materializer` 从完整日志确定性重建派生状态（内置 `KV`）。
- `cmd/stress`：高并发超时重试压测工具；`cmd/powerloss`：断电/撕裂写/重启
  重放验证工具。

所有校验在 `go test -race` 下通过，并包含子进程硬退出（`os.Exit(137)`，
模拟 SIGKILL/断电）后的重放验证。

## 问题与设计对照

| 原始风险 | 本方案的应对 |
| --- | --- |
| 仅靠内存记录近期请求号，重启后丧失去重记忆，重发二次生效 | 每个已提交请求都先有 CRC 帧 WAL 记录；`Open` 用快照 + WAL 尾部重建滑动表，重放只建索引/状态，绝不重新走提交路径、不追加记录 |
| 全局锁 + 扫描日志重放卡住并发组提交唤醒 | 重放在 `GroupCommit` 启动**之前**完成，且快照把扫描缩到尾部；提交热路径只用 channel/原子量，`Log` 的锁不跨 I/O、不参与唤醒 |
| 并发同 ID 同时提交产生重复记录 | `sync.Map` in-flight flight 合并同 ID 首请求；只有一个 pipeline 入队；刷盘后才准入去重表，重试返回同一 `Seq/Offset` 回执 |
| 批次写一半断电（撕裂帧/坏 CRC） | 帧头长度 + CRC32C 校验；恢复在首个坏帧处停止，截断有效前缀后继续；未确认的撕裂 ID 可重新提交且序列号续接 |
| 快照写一半损坏 | 临时文件 + `fsync` + 原子 `rename` + 目录 `fsync`；加载校验 magic/长度/CRC，损坏即回退全量 WAL 重放 |
| 上游超时后调用方放弃等待 | 一旦记录进入批次，票据等待不可取消；拥有者 pipeline 用后台上下文完成持久化，超时的调用方重试会挂到同一 flight 或命中重建后的表 |

## 快速上手

```go
import (
    "context"
    "prescreen.local/ps-4f67a2d7ad/engine"
)

e, err := engine.Open(context.Background(), engine.Options{
    Dir:         "/var/lib/doce",      // wal.log + dedup.snapshot
    TableSize:   1_000_000,            // 滑动窗口容量，需覆盖上游重试时长/在途请求
    SnapshotEvery: 10_000,            // 每 1 万次提交写一次原子快照
    BatchMax:    256,                  // 组提交最大批
    BatchLinger: 2 * time.Millisecond, // 攒批等待
    Materializer: engine.NewKV(),      // 可选：派生状态（也可自定义 Apply）
})
if err != nil { log.Fatal(err) }
defer e.Close()

payload := engine.Write{Key: "order:1", Value: []byte("done")}.Encode()
receipt, err := e.Commit(ctx, "REQ-20261209-0001", payload)
// 上游超时后用同一 request ID 重发：
retry, err := e.Commit(ctx, "REQ-20261209-0001", payload)
// retry.Seq == receipt.Seq && retry.Offset == receipt.Offset，且 WAL 中只有一帧
```

独立使用各组件：

```go
tbl := dedup.New(dedup.Options{MaxEntries: 100_000, TTL: 24 * time.Hour})
_ = dedup.SaveSnapshot("dedup.snapshot", tbl.Snapshot())
snap, _ := dedup.LoadSnapshot("dedup.snapshot")
tbl.Restore(snap)

lg, _ := wal.Open(wal.Options{Path: "wal.log"})
gc := wal.NewGroupCommit(lg, wal.BatchConfig{MaxBatch: 128, MaxLinger: 2 * time.Millisecond})
ticket, _ := gc.Submit(ctx, wal.Record{ID: "req-1", Payload: []byte("...")})
result, _ := ticket.Wait() // 批次 fsync 后唤醒
_ = gc.Flush(ctx)         // 持久化屏障
```

## 目录结构

```
dedup/table.go        滑动去重表（环形窗口/TTL）+ 原子快照编解码
dedup/table_test.go   窗口淘汰、TTL、快照往返与损坏
wal/log.go            CRC32C 帧 WAL：批量追加、扫描、撕裂尾恢复、独立 ScanFile
wal/barrier.go        GroupCommit 零锁攒批、单次 write+fsync、ticket 唤醒、Flush 屏障
wal/*_test.go         帧编解码、撕裂/坏 CRC、合批计数、屏障顺序、并发票据
engine/engine.go      Engine：Commit 去重/flight 合并、Open 快照+尾部快速重建、Close
engine/kv.go          Write 编码与计数 KV Materializer
engine/*_test.go       顺序/并发 exactly-once、重启、快照尾部重建、损坏回退、压测、断电
cmd/stress/main.go    高并发超时重试压测工具（独立扫描 WAL 校验）
cmd/powerloss/main.go 撕裂写 + 两次重启的断电重放验证工具
scripts/verify.sh     gofmt/vet/build/race 全量测试 + 两个工具一键验证
```

## 验证

```bash
# 一键全量验证（需要 gcc/cgo 以启用 -race）
./scripts/verify.sh

# 仅竞态 + 全部测试
go test -race -count=1 ./...

# 高并发超时重试压测（可调规模）
go run ./cmd/stress -workers 64 -ids 2000 -ops 200

# 断电/撕裂/重启重放验证
go run ./cmd/powerloss -ids 300

# 基准
go test -run='^$' -bench='BenchmarkEngine' -benchtime=200ms ./engine
```

当前环境实测（普通容器、单盘）：`cmd/stress -workers 64 -ids 2000 -ops 200 -fanout 8`
共 14,400 次调用（含 1,217 次模拟超时），2,000 个唯一 ID 产生 2,000 条 WAL
记录、65 次 fsync（约 30.8 条/ fsync），重复 ID 与重复物化均为 0；
`go test -race ./...` 全部通过。

## 语义边界与运维注意

- 去重窗口（`TableSize` / `TableTTL`）必须覆盖上游最大重试时间跨度与在途
  请求数；超出滑动窗口的极晚重试按窗口语义视为新请求。WAL 本身保留全部帧，
  未来可在此基础上加段压缩/布隆索引而不改变提交协议。
- `Commit` 成功返回即代表记录已 `fsync` 落盘且去重索引已准入；派生
  `Materializer` 需确定性可重放（重启会对完整 WAL 重放）。物化失败只计数并
  记录于 `Stats().MaterializeErrs`，不会重复提交；下次 `Open` 重放对账。
- 引擎要求 `Close` 前调用方停止发起新 `Commit`（常规优雅停机）；`Close` 会
  等待所有在途提交 pipeline 完成再写最终快照并关闭屏障与日志。
- 快照采用同目录临时文件 + 原子 rename；WAL 恢复只截断首个坏帧之后的尾
  部（对应断电时未完成的批次），有效前缀不受影响。
