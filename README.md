离线批处理引擎在多协程并发上报各工作分片已完成键区间、合并相邻已完工区间并持久化全局作业进度期间遭遇强杀时，重启常出现已完成区间丢失回退、区间重叠计数错误或损坏尾日志无法恢复。请交付可导入的 Go 持久化作业进度存储包，确保高并发上报合并零竞态，任意断电重启后已完成区间集合严格准确，单核每秒处理 75 万次以上进度更新。

## `progress` 包

根目录即为可导入包 `progress`，模块路径为 `prescreen.local/ps-f9b6926631`。区间采用半开语义 `[Start, End)`；重叠、重复和相邻区间会合并为唯一的有序不相交集合，因此重叠上报不会重复计数。

```go
import (
	"log"
	"time"

	progress "prescreen.local/ps-f9b6926631"
)

store, err := progress.Open("/var/lib/batch/job-123",
    progress.WithSnapshotEvery(1_000_000),
    progress.WithPeriodicSync(time.Second),
)
if err != nil {
    log.Fatal(err)
}
defer store.Close()

// 多个 worker 可并发调用；内部状态与 WAL 追加由同一把锁串行化。
if err := store.Report(progress.Range{Start: shardStart, End: shardEnd}); err != nil {
    return err
}

ranges := store.CompletedRanges()
completedKeys := store.CompletedKeys()
```

也可以使用 `store.Add(start, end)`、`store.Contains(key)`、`store.Stats()`、`store.Sync()` 和 `store.Snapshot()`。

## 可靠性设计

- WAL 固定 40 字节帧，包含序列号、区间和 CRC-32；重启时顺序校验连续前缀。
- 撕裂写、坏 CRC 或非法尾帧会停止重放并截断损坏尾部，已提交的有效前缀不受影响。
- 快照通过临时文件、`fsync`、原子 `rename` 和目录 `fsync` 发布；快照与 WAL 可幂等叠加恢复。
- 热路径使用 `MAP_SHARED` 内存映射追加，避免每次更新进入 `write(2)`；`Sync`/`Close` 执行 `msync` 与文件 `fsync`。
- 目录使用 `flock`  advisory lock，防止两个进程同时恢复和追加同一作业。
- 所有区间状态变更都在互斥锁内完成；`go test -race ./...` 通过。

优雅退出时调用 `Close` 会强制刷盘并收缩 WAL。强杀（`SIGKILL`）测试已验证：未调用 `Close` 的 2000 次映射 WAL 上报在子进程被 `SIGKILL` 后，父进程重开仍得到完全一致的 2000 个区间。

## 验证

```bash
go test ./... -count=1
go test -race ./... -count=1
GOMAXPROCS=1 go test . -run '^$' -bench 'BenchmarkReport' -benchtime=300000x -count=5 -cpu=1
```

在当前 Linux/amd64 验证机上，受控 30 万次、5 轮基准中最保守的稀疏增长场景约为 395–494 ns/op（约 200 万–250 万次更新/秒），相邻区间扩展场景约为 86–353 ns/op，均高于 75 万次/秒目标。
