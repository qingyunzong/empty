# backupguard

`backupguard` 是一个仅使用 Go 标准库的可导入包，用于流式增量备份中的三类协调问题：

- 非阻塞备份保留游标注册锁与保留水位注册表；
- 分段 SHA-256 哈希、前锚链和可持久化检查点；
- 与后台清理协程协调的安全截断。

模块路径：

```go
import "prescreen.local/ps-32d12f2b77/backupguard"
```

## 安全协议

每个段是不可变对象，提交哈希覆盖序号、前一段哈希、载荷长度和载荷：

```text
Hash(segment) = SHA256(seq || PrevHash || len(payload) || payload)
```

备份游标按以下顺序推进：

1. `Manager.OpenSession` 从 `CheckpointStore` 加载恢复锚点，获取该游标 ID 的非阻塞注册锁，并注册保留游标。
2. `BackupSession.Run` 从 `Checkpoint.NextSeq` 拉取段，重新计算段哈希并校验 `PrevHash == Checkpoint.LastHash`。
3. 将段幂等写入远端 `Sink`；同一序号的重试必须可覆盖或校验为相同内容。
4. 保存检查点。`FileCheckpointStore` 使用同目录临时文件、`fsync` 和原子 `rename`。
5. 原子推进 `Cursor` 的连续确认位置。
6. `Truncator` 在注册表读锁保护下取所有游标 `LastSeq` 的最小值作为删除水位，并删除 `seq <= SafeThrough` 的段。注册表写锁用于注册/注销，因此删除批次期间不会插入更低的新水位。

网络断连或 `Sink` 返回 `ErrSinkDisconnected` 时，检查点停留在最后一个连续确认位置；下一次调用同一个 `BackupSession.Run` 会从哈希锚点重拉未确认段。即使失败的写请求已到达远端，`MemorySink` 和生产 Sink 也应按序号幂等处理。

日志发布路径不调用保留注册表或截断器。`SegmentLog.Publish` 只分配单调序号、计算段哈希并写入本地段表；清理竞争由 `SegmentLog` 自己的读写锁和删除接口处理。

## 快速使用

```go
package main

import (
	"context"
	"errors"
	"log"

	"prescreen.local/ps-32d12f2b77/backupguard"
)

func main() {
	ctx := context.Background()
	localLog := backupguard.NewSegmentLog()
	registry := backupguard.NewRegistry()
	checkpoints := backupguard.NewMemoryCheckpointStore()
	manager := backupguard.NewManager(localLog, registry, checkpoints)
	truncator := backupguard.NewTruncator(registry, localLog)
	remote := backupguard.NewMemorySink()

	session, err := manager.OpenSession(ctx, "backup-primary")
	if err != nil {
		log.Fatal(err)
	}
	defer session.Close()

	if _, err := localLog.Publish([]byte("first persisted segment")); err != nil {
		log.Fatal(err)
	}

	for {
		_, err := session.Run(ctx, remote, backupguard.RunOptions{MaxSegments: 64})
		switch {
		case errors.Is(err, backupguard.ErrSinkDisconnected):
			continue // 重连后从检查点锚点继续。
		case errors.Is(err, backupguard.ErrCaughtUp):
			if err := remote.VerifyContiguous(localLog.HighWater()); err != nil {
				log.Fatalf("backup hole: %v", err)
			}
			return
		case err != nil:
			log.Fatal(err)
		}

		if _, _, err := truncator.TryTruncate(); err != nil {
			log.Fatal(err)
		}
	}
}
```

生产环境可实现 `backupguard.Sink` 对接对象存储或远端备份服务，并用 `backupguard.NewFileCheckpointStore(dir)` 替换内存检查点存储。若本地引擎不是内存实现，只需提供满足 `SegmentSource` 和 `SegmentDeleter` 的文件段存储。

## 测试与压测

所有测试均使用标准库，不依赖网络或第三方模块。

```bash
gofmt -w backupguard
go vet ./...
go test -count=1 ./...
go test -race -count=1 ./...
```

并发写删、断点续传和完整副本校验：

```bash
go test -race -run '^TestConcurrentWriteDeleteAndResume$' -count=1 -v ./backupguard

# 重复调度轮次
go test -race -run 'TestConcurrentWriteDeleteAndResume|TestRegistryTruncationConcurrentRegistration' -count=20 ./backupguard

# 扩大压测规模：4 个写者，每写者 250 段，共 1000 段
BACKUPGUARD_STRESS_PER_WRITER=250 \
  go test -race -run '^TestConcurrentWriteDeleteAndResume$' -count=1 -v ./backupguard
```

写入路径基准：

```bash
go test -bench='BenchmarkSegmentPublishBaseline|BenchmarkCoordinatedPipeline' \
  -benchtime=1000x -run='^$' ./backupguard
```

最近一次环境中的代表性结果：

- `go test -race -count=1 ./...`：全部通过，无 data race。
- 20 轮并发压测/注册竞争重复执行：全部通过。
- 1000 段扩展压测：触发 99 次故障重连，远端 `VerifyContiguous(1000)` 通过。
- 默认 160 段压测：4 写者并发发布，清理线程按游标水位删除，故障 Sink 每 11 次写入断连，最终副本无空洞且哈希链完整。
