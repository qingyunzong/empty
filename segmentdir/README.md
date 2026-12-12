# segmentdir — 崩溃安全的持久化段目录

`segmentdir` 是一个零外部依赖的 Go 包，为嵌入式列存引擎管理不可变、带键范围
（`[MinKey, MaxKey]`）的数据段，解决三类并发与崩溃问题：

1. **活跃快照引用的段被误回收** — 快照通过原子引用计数钉住其观察到的每个段；
   过期段仅在“已离开活跃集合”且“无任何快照引用”时才被回收。
2. **新旧段键范围重叠** — 每次注册/提交都在加锁状态下对“提交后的完整活跃集合”
   做邻接区间重叠校验，校验失败不写日志、不改状态，活跃段的键空间始终两两不相交。
3. **目录尾损坏无法加载** — 所有状态变更以「长度分帧 + CRC32」记录追加到
   `manifest.dat`；崩溃只可能留下半截尾帧，重放时停在最后一个完整帧并截断坏尾。

## 核心抽象

- `Register(NewSegment)`：注册一个不可变段并立即生效，分配全局唯一 `ID`。
- `Commit(added, removedIDs)`：多段合并/替换的**原子提交**，整条批次编码为单条
  日志记录、单次状态转换；崩溃后要么整批可见、要么完全不可见。
- `Snapshot()` / `Release()`：一致性只读视图，按 `MinKey` 排序返回活跃段，并在其
  生命周期内钉住引用。
- `Checkpoint()`：把当前活跃集合压缩成单条检查点记录，临时文件 + fsync + 原子
  rename + 目录 fsync 替换旧 manifest，限制日志增长。
- `WriteSegmentFile()`：临时文件 + 原子 rename 的段数据写入辅助。
- 后台回收协程延迟删除无引用的过期段文件；`NoReclaim` / 自定义 `ReclaimFunc`
  可接管存储回收。

## 持久化与崩溃模型

```
manifest.dat = MAGIC | frame* | (可能的半截坏尾)
frame        = uvarint(len) | uvarint(crc32(payload)) | payload
payload      = register | commit | checkpoint
```

- 每帧一次 `write` 系统调用，崩溃只能产生“整帧”或“部分帧”，部分帧由长度/CRC
  在重放时识别并丢弃。
- 默认后台周期性 fsync（`SyncInterval`）：进程被强杀（SIGKILL/OOM/panic）不会
  损坏日志，已落页缓存的记录全部存活，未 fsync 的坏尾被丢弃。
- `SyncAlways: true` 每次变更都 fsync，额外抵御掉电。
- 打开时重放完整前缀重建 `entries` 与有序 `active`，将不在活跃集合的段标记为
  过期并入队回收，因此孤儿段文件在重启后被清理。

## 并发模型

- 读路径（`Lookup`/`Snapshot`/`Stats`）持 `RLock`，与彼此完全并行；写路径
  （`Register`/`Commit`）持写锁串行化状态转换。
- 引用计数为原子操作；快照只能在 `RLock` 下钉住 **active** 段，而段进入
  obsolete 必须拿到写锁，因此过期后不可能再获得新引用，回收 CAS 只会成功于
  “无引用且已过期”的段。
- 回收由单一后台协程串行执行，避免双重回收；`reclaimRun` 锁让同步回收与后台
  回收互斥，行为确定。

## 性能（GOMAXPROCS=1，Intel i7-1360P）

| 基准 | 吞吐 | 分配 |
| --- | --- | --- |
| `Lookup`（点查） | ~1870 万 ops/s | 0 B/op |
| `Snapshot`（4 段小快照） | ~600 万 ops/s | 3 allocs |
| 读多写少混合（90% 读） | ~210 万 ops/s | 3 allocs |
| 通用混合负载 | ~67 万 ops/s | 6 allocs |
| `Commit`（单段替换 + 日志写） | ~32 万 ops/s | 17 allocs |

纯读与典型读多写少负载单核均显著超过 75 万 ops/s；提交类操作的吞吐受日志
写入系统调用约束，默认后台 fsync 已将 fsync 移出热路径。

## 快速上手

```go
d, err := segmentdir.Open("/var/lib/engine/segs", segmentdir.Config{
    SyncAlways: true,
})
if err != nil { return err }
defer d.Close()

seg, err := d.Register(segmentdir.NewSegment{
    File: "part-0001.seg",
    MinKey: []byte("user-0000"),
    MaxKey: []byte("user-0999"),
    Size:    4096,
})

snap, _ := d.Snapshot()
for _, s := range snap.Segments() {
    // s 在 Release 前保证不会被回收
    _ = s
}
snap.Release()
```

## 测试

```bash
go test ./segmentdir/            # 功能 + 崩溃模糊 + 恢复
go test ./segmentdir/ -race      # 竞态检测
GOMAXPROCS=1 go test ./segmentdir/ -run '^$' -bench .
```
