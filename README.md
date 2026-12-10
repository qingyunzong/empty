# mvcc — 并发多版本内存索引与安全空间回收

模块路径：`prescreen.local/ps-92561f09ad`  
根包名：`mvcc`

该包提供可导入的 Go 多版本并发键值索引：

- 读快照与高频写并发执行，快照内读取严格保持创建时刻的一致性。
- 版本链节点发布后不可变；回收时构造新链并原子换头，从不覆写仍可能被读者引用的节点。
- 回收器只保留每个活跃快照所需的可见枢轴（pivot）与当前最新版本；长耗时快照不会钉住所有中间版本。
- 快照退出使用显式 `Close/Release`，并以 `runtime.SetFinalizer` 作为通知丢失时的兜底。
- 持久化模式使用 WAL 先写后发布；checkpoint 通过临时文件 + fsync + 原子 rename 安装，崩溃后重放 WAL 前缀。
- 单核读取约 900 万次/秒、写入约 300 万次/秒、混合并发约 100 万次/秒（本机基准，见下文）。

## 快速开始

```go
import (
    "fmt"

    mvcc "prescreen.local/ps-92561f09ad"
)

func main() {
    idx := mvcc.New()
    defer idx.Close()

    _ = idx.Put("user:1", []byte("alice"))

    snap := idx.Snapshot()          // 只读一致性快照
    defer snap.Close()

    _ = idx.Put("user:1", []byte("bob"))
    _ = idx.Delete("user:2")

    v, _ := snap.GetString("user:1")
    cur, _ := idx.GetString("user:1")
    fmt.Println(v, cur)             // alice bob
}
```

`Get`/`Put`/`Delete` 的键和值接受 `string`、`[]byte`、整数、无符号整数、浮点、
`bool` 和 `fmt.Stringer`。也可以使用类型明确的 `PutString`、`PutBytes`、
`GetString`、`GetBytes`。返回值始终是调用方私有的副本。

## 快照隔离

```go
snap := idx.Snapshot()
defer snap.Close()

value, ok := snap.Get("key")
keys := snap.Keys()

it := snap.NewIterator()
for it.Next() {
    fmt.Println(it.KeyString(), string(it.Value()))
}
```

快照的 `Seq()` 是创建时的已提交序号。读取时选择 `version.seq <= snap.seq`
的最新版本，因此并发写不会改变快照可见内容。快照创建与回收在锁序上互斥，
不会出现“快照刚创建、其需要的旧版本已被回收”的窗口。

`Close`、`Release`、`Done` 是幂等的。若调用方丢失退出通知，快照对象不可达后
finalizer 会自动注销读取者并触发回收，旧版本不会永久滞留。

## 垃圾回收

- 默认每 4096 次提交做一次增量回收；`WithGCInterval(n)` 可调整，`0` 关闭自动回收。
- `idx.Collect()` / `idx.GC()` 可显式触发，返回本次删除的版本数。
- 快照关闭时默认触发回收；可用 `WithGCOnSnapshotClose(false)` 关闭。
- 版本节点永不原地修改。回收只在新链中保留头版本、各活跃快照的枢轴版本，
  然后原子替换链头；正在遍历旧链的读者仍然看到完整、未撕裂的旧链。
- 每个 shard 维护 `dirty`/`stale` 键集合；只有发生过写入或活跃快照集合变化
  的键才会被重新扫描，避免全表扫描。

回收正确性要点：若活跃快照集合为 `R`，版本 `v` 只有在存在 `r ∈ R` 使
`v.seq <= r < next.seq` 时才是某个快照的枢轴，必须保留。最新头版本始终保留。

## 持久化与异常恢复

```go
idx, err := mvcc.Open("/var/lib/myindex", mvcc.WithSyncWrites(true))
if err != nil {
    panic(err)
}
defer idx.Close()

if err := idx.Put("k", "v"); err != nil {
    panic(err)
}
if err := idx.Sync(); err != nil {
    panic(err)
}
```

目录内容：

- `WAL`：追加式预写日志，每条记录包含长度、CRC32、类型、序号、键和值。
- `SNAPSHOT`：最近一次 checkpoint，CRC 校验，原子安装。
- `LOCK`：进程级 `flock`，防止两个进程同时写同一目录。

写路径在内存发布之前追加 WAL。`WithSyncWrites(true)` 在发布前 `fsync`，保证掉电
持久性；默认仅写入操作系统页缓存，进程崩溃（非掉电）后仍可恢复。

恢复流程：

1. 校验并加载 `SNAPSHOT`。
2. 从 `WAL` 顺序重放 `seq > checkpoint.seq` 的完整、CRC 正确的记录。
3. 末尾不完整记录或校验失败记录被截断到最后一条完整记录。

checkpoint 顺序：

1. 写 `SNAPSHOT.tmp` 并 `fsync`。
2. `rename` 为 `SNAPSHOT`。
3. `fsync` 目录。
4. 截断 WAL。

在任意一步崩溃，磁盘上要么是旧 checkpoint + 完整 WAL，要么是新 checkpoint +
可重放 WAL，不会出现半应用逻辑状态。只读模式不会创建或修改任何文件。

## 主要 API

| 操作 | 方法 |
| --- | --- |
| 内存索引 | `New`, `NewIndex`, `NewMVCCIndex`, `NewMemory`, `InMemory` |
| 持久索引 | `Open`, `OpenIndex`, `OpenMVCCIndex`, `MustOpen` |
| 写 | `Put`, `Set`, `Insert`, `Update`, `Delete`, `Del`, `Remove`, `DeleteIfExists` |
| 读 | `Get`, `GetString`, `GetBytes`, `Has`, `Exists`, `Contains`, `Lookup` |
| 快照 | `Snapshot`, `NewSnapshot`, `CreateSnapshot`, `BeginSnapshot`, `Begin`, `View` |
| 回收 | `Collect`, `GC`, `RunGC`, `Reclaim`, `Compact`, `ReclaimableVersions` |
| 持久化 | `Sync`, `Flush`, `Checkpoint`, `Close` |
| 观测 | `Stats`, `Len`, `Count`, `Seq`, `Sequence`, `SnapshotCount`, `MinSnapshotSeq` |

`prescreen.local/ps-92561f09ad/mvcc` 与
`prescreen.local/ps-92561f09ad/index` 也提供同一套类型和构造函数的重导出，
便于按包路径导入。

## 并发与性能

索引使用 64 个默认 shard（`WithShards` 可调），每个 shard 独立 `RWMutex`。
写提交由全局 `writeMu` 排序，以保证快照序号与已发布版本前缀一致。读路径只取
shard 读锁获得链头，随后无锁遍历不可变版本链。

本机（13th Gen Intel i7-1360P，`GOMAXPROCS=1`）基准：

| 基准 | 结果 |
| --- | --- |
| `BenchmarkIndexGet` | 约 100–110 ns/op，约 900 万次/秒 |
| `BenchmarkSnapshotGet` | 约 115–160 ns/op，约 800 万次/秒 |
| `BenchmarkIndexPut` | 约 310–410 ns/op，约 250–320 万次/秒 |
| `BenchmarkConcurrentMixed` | 约 0.7–1.3 µs/op，约 75–140 万次/秒 |
| `BenchmarkPersistentPutNoFsync` | 约 1.1 µs/op，约 90 万次/秒 |

均明显高于单核每秒 50 万次的要求。实际结果随硬件、键值大小和 `SyncWrites`
配置变化；`WithSyncWrites(true)` 每次提交 `fsync`，吞吐由存储设备决定。

## 验证

```bash
go test ./...
go test -race ./...
GOMAXPROCS=1 go test -run '^$' -bench . -benchtime=2s -cpu=1
```

测试覆盖：基本读写、快照隔离、多快照枢轴保留、长快照下的版本数量上界、
并发读写 + 回收、finalizer 兜底、WAL-only 恢复、checkpoint + WAL 恢复、
撕裂 WAL 尾记录、坏 CRC、进程锁、只读模式和大批量键恢复。
