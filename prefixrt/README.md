# prefixrt — 持久化并发前缀路由表

`prefixrt` 是一个可直接导入的 Go 包，为软件定义路由控制面提供 IPv4/IPv6
CIDR 最长前缀匹配（LPM）路由表，面向「多协程高并发查改 + 批量原子更新 +
过期路由清理 + 快照持久化 + 任意崩溃恢复」的场景。

- 导入路径：`prescreen.local/ps-a7189b3dfa/prefixrt`
- 仅依赖 Go 标准库，无第三方依赖。

## 设计概览

### 1. 无锁读、写时复制（COW）的 Patricia trie

- 每个地址族（V4/V6）各维护一棵压缩二进制 Patricia trie，节点保存绝对前缀。
- 节点一经发布即不可变。任何增/删/改都只复制受影响路径上的节点，构造一棵
  新树，然后通过 `atomic.Pointer[view]` 一次性发布新的不可变 `view`。
- 读路径只加载一次原子指针，随后无锁遍历，因此**读写之间、读读之间零竞态**，
  `go test -race` 干净通过。
- 写路径由一把互斥锁串行化，保证树结构更新与 WAL 追加顺序一致；读路径完全
  不进入这把锁。

### 2. 严格原子的批更新

- `Batch([]Op)` 把若干 `Upsert / Delete / SwitchNextHop` 编码成**一条** WAL
  记录，先落盘，再在内存中整批应用并单次发布。
- 读视图只可能是「批之前」或「批之后」，绝无部分可见的中间态。
- 崩溃重放以整条记录为最小单位：撕裂/校验失败的尾记录被当作从未提交而丢弃，
  因此恢复后同样不会出现半批数据。

### 3. WAL + 快照的崩溃一致性

磁盘目录包含三类文件：

| 文件 | 作用 |
| --- | --- |
| `wal.log` | 只追加的预写日志，记录带 CRC32 校验的帧 |
| `snapshot.idx` | 当前持久化快照（路由索引），整文件 CRC32 校验 |
| `snapshot.prev` | 上一份快照，作为损坏时的回退副本 |

- 每帧布局 `type | u32 len | payload | u32 crc32`，任何撕裂写都能被 CRC 检出。
- 快照通过「临时文件 + fsync + 原子 rename」发布；发布前把旧索引改名为
  `snapshot.prev`，再 `fsync` 目录。崩溃在任意时刻都至少保留一份完整索引：
  新索引损坏则回退旧索引，两份都不可用则从空状态重放 WAL。
- 快照成功后写入世代标记并轮转（清空）WAL。恢复时：加载快照 → 重放世代标记
  之后的完整 WAL 记录 → 截断未提交尾帧。LPM 不会「退回旧值」，因为恢复结果
  与最后一次成功提交的状态严格一致。

### 4. 过期路由（TTL）

- `Route.TTL > 0` 时记录绝对 `ExpiresAt`；为 0 表示永不过期。
- 查找在命中时惰性判断过期，过期路由视为不存在（不影响无分配热路径）。
- 可选的后台 sweeper（`WithSweeper`）周期性把过期路由作为**单条原子批**删除
  并持久化，避免清理过程产生部分可见。

### 5. 持久化档位（SyncMode）

| 模式 | 语义 | 适用 |
| --- | --- | --- |
| `SyncAlways`（默认） | 每次提交都 flush+fsync，调用返回即抗掉电 | 最强持久化 |
| `SyncInterval` | 组提交，按 `WithSyncInterval` 周期 fsync | 高写入吞吐，暴露窗口受限 |
| `SyncDisabled` | 仅写 OS page cache，不主动 fsync | 极致吞吐；仍保证一致性，仅可能丢失最近未刷盘尾帧 |

三种模式都保证**绝不会产生损坏或不一致的视图**，区别仅在崩溃时可能丢失多少
最近写入。

## 快速开始

```go
tbl, err := prefixrt.Open("/var/lib/route",
    prefixrt.WithSyncMode(prefixrt.SyncInterval),
    prefixrt.WithSweeper(time.Second),
)
if err != nil { panic(err) }
defer tbl.Close()

p := prefixrt.MustParsePrefix("10.2.0.0/16")
_ = tbl.Upsert(prefixrt.Route{Prefix: p, NextHop: "spine-b", TTL: 30 * time.Second})

// 零分配的转发热路径
var r prefixrt.Route
if tbl.LookupTo("10.2.3.4", &r) {
    // r.NextHop ...
}

// 原子批：批量切换下一跳 + 增删
_ = tbl.Batch([]prefixrt.Op{
    prefixrt.SwitchNextHop("spine-a", "spine-c"),
    prefixrt.Delete(prefixrt.MustParsePrefix("172.16.0.0/12")),
})

_ = tbl.Snapshot() // 持久化索引并轮转 WAL
```

## 性能

单 goroutine 基准（Linux amd64，`SyncDisabled`，5 万条路由）：

| 基准 | 吞吐 | 分配 |
| --- | --- | --- |
| `BenchmarkLookupTo`（零分配 LPM） | ~1500 万 ops/s | 0 B/op, 0 allocs |
| `BenchmarkUpdate`（COW 更新 + WAL 编码） | ~90 万 ops/s | 有分配（COW 固有） |
| `BenchmarkMixedReadWrite` | ~680 万 ops/s | — |

查找与更新的单核算力均显著超过 80 万 ops/s 的目标。COW 更新的分配主要来自
按 trie 深度克隆不可变节点，这是无锁读与零竞态的固有代价。

## 恢复正确性验证

- `TestTrieRandomLPM`：随机增删下与暴力参考实现逐探测比对 LPM。
- `TestCrashFuzz`：随机增删改 + 随机字节截断 WAL + 随机损坏快照后重开，
  校验恢复视图与磁盘上实际存活的提交完全一致，且从不返回损坏错误。
- `TestTornWALTailIsDiscarded` / `TestCorruptSnapshotFallsBack`：撕裂尾帧丢弃、
  损坏索引回退备份。
- `TestConcurrentNoRace` / `TestBatchVisibilityAtomic`：`-race` 下并发查改与
  批更新原子可见性。
