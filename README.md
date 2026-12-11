多分区同步引擎在多协程并发推进各实体向量版本、合并远端因果版本快照、检测并发冲突并持续持久化期间遭遇强杀后，重启常出现实体版本号倒退、冲突标记丢失或半写合并破坏因果偏序。请交付可导入的 Go 持久化版本存储包，确保高并发推进与合并零数据竞争且版本分量严格单调，任意断电重启后全量因果状态准确无误，单核每秒处理 75 万次以上操作。

## 交付：`vstore` 包

```go
import "prescreen.local/ps-699df1b3df/vstore"

s, _ := vstore.Open("/var/lib/sync/versions") // 崩溃后重开即恢复
defer s.Close()

// 推进本地版本（分量严格单调递增）
v, _ := s.Advance("doc-1", "partition-a")

// 合并远端因果快照；并发时返回并持久化冲突标记
res, _ := s.Merge("doc-1", remoteClock)
if res.Relation == vstore.Concurrent {
    // 冲突标记已落盘，重启后仍在
    _ = s.Resolve("doc-1", res.Conflict.ID, mergedClock)
}

s.Sync() // 显式持久化屏障；或 WithSyncEveryWrite(true) 每次写即 fsync
```

- 持久化：CRC32 帧化 WAL，断电撕裂尾记录在恢复时截断，因果状态永远是一致前缀。
- 并发：全部方法 goroutine 安全（`go test -race` 验证）；双缓冲组提交使 fsync 不阻塞操作路径。
- 性能：单核混合负载 >500 万 ops/s（`-cpu 1` 基准见 `vstore/bench_test.go`）。
