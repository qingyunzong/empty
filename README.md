# flipcommit：清单原子翻转日志 + 分布增量对账 + 孤儿清理

多层级键值对引擎后台整并旧表、生成新分片时，必须同时让两类状态达成一致：

- **版本清单（Manifest）**：当前生效的底层分片文件列表、Key 范围与校验和；
- **全局范围分布直方图（Histogram）**：各 Key 区间的关键点计数，供后续均衡切割。

若“清单指针已翻转、直方图仍在原地更新”中途掉电，重启后调度器会按旧分布切割新分片，造成持续严重倾斜。本仓库交付一个**可导入的 Go 包** `prescreen.local/ps-5ccd1f8de7/flipcommit`，用“单条校验和翻转日志 + 原子指针 + 幂等对账 + 孤儿清扫”消除该双提交窗口，并以并发合并、13 个切点 × 多故障模式矩阵、子进程真实 SIGKILL 与 `-race` 验证状态收敛。

## 交付内容

- `flipcommit/`：核心包（仅依赖标准库，Go 1.22+）。
  - `frame.go`：`flip.log` 定长帧编解码（`FLIP` 魔数 + 版本 + 长度 + CRC32 + JSON），崩溃尾/校验失败帧扫描与截断。
  - `types.go` / `model.go`：清单、直方图、提交记录、`FaultController` 与 13 个命名切点、哨兵错误、报告结构。
  - `store.go`：目录布局、temp+fsync+rename 原子写、目录 fsync、`flock` 单属主、SHA-256。
  - `engine.go` / `recovery.go`：`Open`（加锁 + 自动恢复）、`Merge` 串行事务管线、`Reconcile`、`Verify`、状态访问器。
  - `hist.go`：直方图增量 `delta` 回放、版本追平、与清单派生总量对账、漂移/损坏时权威重建。
  - `cleanup.go`：`staging/`、`*.tmp`、无提交记录的 manifest、未被当前清单引用的 `tables/` 孤儿自动清理，支持 `trash/` 隔离。
  - `*_test.go`：基础/重启/清理/锁/非法请求、切点崩溃与错误矩阵、日志尾损伤、连续崩溃、并发合并与并发对账、子进程 SIGKILL 矩阵、可运行 Example。
- `cmd/flipcommit-demo/main.go`：端到端演示命令（可重复运行，重启幂等）。

## 磁盘布局

```
<root>/
  LOCK                              # flock 互斥锁（进程死亡由内核释放）
  flip.log                          # 原子翻转 WAL：每条 CommitRecord 一帧
  manifests/MANIFEST                # 原子指针 -> manifest-<version>.json
  manifests/manifest-000...N.json   # 不可变完整清单载荷（记录内嵌同内容）
  hist/HISTOGRAM                    # 原子直方图快照 {version, buckets}
  staging/txn-<id>/                 # 构建中的半成品分片
  tables/                           # 已发布的在线/待退役表文件
  trash/<category>/                 # Quarantine 模式下的孤儿隔离区
```

## 提交协议（故障下为何绝对同步）

1. 调用方 `Build(stagingDir)` 写出新分片；引擎校验后逐文件 fsync、SHA-256，再原子 rename 到 `tables/` 并 fsync 目录。
2. 组装**完整新 Manifest** 与 `HistDelta`/`HistAfter`，把二者放进同一条 `CommitRecord`，追加 `flip.log` 并 **fsync**——这是唯一原子提交点。记录同时携带完整清单，日志自包含、可重建一切。
3. 提交后幂等收尾：写 `manifest-<v>.json` 并原子翻转 `MANIFEST` 指针；按版本回放增量 delta 更新 `HISTOGRAM`，再用清单派生总量校验；删除 `Retire` 旧表；清扫 staging/temp/孤儿。
4. 重启 `Open` 持 flock 后重放日志：截断撕裂/坏 CRC 尾帧；对最后一条完整提交补做所有未完成收尾；直方图先增量追平再与清单对账（漂移即重建）；清理全部无主半成品。

关键性质：提交点之前的崩溃 → 事务回滚到上一完整版本，已发布但无记录引用的分片被清理；提交点之后任意切点崩溃（含“清单已翻、统计未更”的精确窗口）→ 恢复后必然收敛到与一次干净合并完全相同的清单、直方图、文件字节与文件集合。

## 快速使用

```go
import "prescreen.local/ps-5ccd1f8de7/flipcommit"

engine, _ := flipcommit.Open(dataDir, flipcommit.Config{BucketCount: 8})
defer engine.Close()

res, err := engine.Merge(ctx, flipcommit.MergeRequest{
    Retire: []string{"tables/old-a.sst"}, // 当前清单中被替换的路径
    Build: func(staging string) ([]flipcommit.ShardSpec, error) {
        // 在 staging 写新分片文件 ...
        return []flipcommit.ShardSpec{{
            Name: "new-a.sst", File: "new-a.sst",
            MinKey: []byte("a0"), MaxKey: []byte("a9"),
            Counts: []uint64{/* 8 个桶的关键点计数 */},
        }}, nil
    },
})
_ = res
report, _ := engine.Reconcile(ctx) // 重启/对账入口，幂等
verify, _ := engine.Verify(ctx)   // OK 表示清单版本=直方图版本且计数一致、文件齐全
```

故障注入：`flipcommit.NewFaultController(flipcommit.FaultPlan{Cut: flipcommit.CutPointerFlip, Mode: flipcommit.FaultCrash})`，通过 `Config.Faults` 注入；模式含 `FaultError`、`FaultCrash`（进程内模拟掉电并关闭句柄）、`FaultTornLog`、`FaultCorruptLog`、`FaultKillProcess`（子进程 SIGKILL）。切点见 `flipcommit.AllCuts()`。

演示：

```bash
go run ./cmd/flipcommit-demo -root ./demo-data
```

## 测试与验证

```bash
go vet ./...
gofmt -l .
go test -count=1 ./...
go test -race -count=1 ./...
go test -race -count=2 -shuffle=on ./...
```

测试覆盖：

- `TestCutPointCrashMatrix` / `TestCutPointErrorMatrix`：13 个切点 × 崩溃/注入错误，逐子用例重开目录并与干净 Golden 根做语义状态、分片字节/哈希、精确文件集合比对，二次 Reconcile 必须零清理、零改写。
- `TestLogTailDamage`：半帧撕裂与 CRC 损坏完整帧均被截断并回滚到 v1，已发布孤儿分片被清扫。
- `TestCrashThenCrashDuringReconcile`：第一次崩在指针翻转、第二次崩在恢复中的直方图临时文件，最终仍收敛 v2。
- `TestSubprocessCrashMatrix`：每个切点重新执行测试二进制并 `SIGKILL` 子进程（无 defer/清理），父进程恢复后与 Golden 一致。
- `TestConcurrentMerges`：16 个 goroutine 各自整并不相交旧表，最终清单/直方图/日志版本等于所有提交的确定性折叠；`TestConcurrentMergeAndReconcile` 在 8 写者 + 2 对账/校验者并发下验证竞态与最终一致性。
- 另有干净合并+重启持久化、增量 delta 精确值、孤儿清理/隔离、flock 互斥、非法请求不变性、同引擎故障后 `Reset`+`Reconcile` 等用例与 `ExampleEngine_Merge`。

最近一次验证环境：Go `go1.27.1 linux/amd64`、gcc 15、`CGO_ENABLED=1`；`go test -race -count=1 ./...` 与 `go test -race -count=2 -shuffle=on ./...` 均通过，日志中无 `DATA RACE`。
