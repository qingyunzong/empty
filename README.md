# taskstate

`taskstate` 是一个可导入的 Go 持久化任务状态包，面向单机调度器进程内的多协程任务抢占、租约续期和结果提交。它用内存状态机提供线性化操作，用带 CRC32C 的 WAL 提供崩溃恢复，并支持快照压缩。

## 快速使用

```go
package main

import (
	"errors"
	"log"
	"time"

	taskstate "prescreen.local/ps-7b27efdf45"
)

func main() {
	store, err := taskstate.Open("/var/lib/scheduler/tasks.wal")
	if err != nil {
		log.Fatal(err)
	}
	defer store.Close()

	if err := store.Create("job-1", []byte("input")); err != nil &&
		!errors.Is(err, taskstate.ErrExists) {
		log.Fatal(err)
	}

	lease, err := store.Claim("worker-a", 15*time.Second)
	if errors.Is(err, taskstate.ErrNoPending) {
		return
	}
	if err != nil {
		log.Fatal(err)
	}

	// A heartbeat must use the latest returned lease.
	lease, err = store.Heartbeat(lease, 15*time.Second)
	if err != nil {
		// ErrLeaseExpired / ErrLeaseLost means the executor no longer owns it.
		log.Print(err)
		return
	}

	if err := store.Commit(lease, []byte("result")); err != nil {
		log.Fatal(err)
	}
}
```

主要 API：

- `Create(id, payload)` 注册任务，ID 在 WAL 生命周期内唯一。
- `Claim(owner, ttl)` 原子抢占一个 pending 任务或已过期租约。
- `Renew` / `Heartbeat` 续租，只有当前 owner + fencing token 可以续期。
- `Commit` / `Complete` 原子提交终态结果，相同结果的重复提交是幂等的。
- `Fail` 记录终态失败，`Release` 主动放弃租约并放回队列。
- `Cancel(id, reason)` 将非终态任务直接置为终态。
- `Get` / `Lookup` / `Tasks` / `Stats` 读取一致的状态副本。
- `Compact()` 写入完整快照并截断其覆盖的 WAL 前缀。

## 一致性语义

- 每个任务在任一时刻至多处于一个有效租约中。租约有效区间为 `[Claim, ExpiresAt)`，到期边界立即失效。
- 每次抢占分配全局单调递增的 `Token`。旧 executor 使用旧 token 的 `Renew`、`Commit`、`Fail` 都会被拒绝。
- `Completed`、`Failed`、`Cancelled` 是终态，永远不会回到 pending 或被重新 claim。
- `Commit` 先校验 owner、token、租约有效期和当前状态，再在同一个临界区内更新内存并追加一条完整 WAL 记录。
- `DurabilityStrict` 下，调用只有在记录写入并 `fdatasync` 成功后才返回。并发调用由单个 WAL 写协程合并成组，共享一次磁盘刷新。
- 进程重启时按序列号顺序重放记录。WAL 尾部不足一个记录头、长度不完整或 CRC 不匹配时，截断到最后一个完整记录并继续启动。
- 文件通过非阻塞 `flock` 独占。一个 WAL 路径同一时刻只能有一个 `Store`。

WAL 记录包含 magic、类型、序列号、payload 长度和 CRC32C。快照使用独立的 magic、长度和 CRC，并通过临时文件 + `rename` + 目录同步原子替换。压缩期间暂停新的状态修改；如果进程在快照落盘后、WAL 截断前崩溃，重启会以快照序列号过滤旧 WAL，不会重复重放。

## 持久化级别

| 模式 | 返回时机 | 进程崩溃 | 突然断电 |
| --- | --- | --- | --- |
| `DurabilityStrict`（默认） | `write + fdatasync` 完成 | 安全 | 安全 |
| `DurabilityProcess` | 记录进入内核 | 安全 | 可能丢失最后一批 |
| `DurabilityNone` | 记录进入内存批次 | 可能丢失 | 可能丢失 |

生产环境应使用默认的 `DurabilityStrict`。`DurabilityProcess` 适合明确接受掉电窗口的场景，`DurabilityNone` 只用于状态机压测。

## 性能

基准环境：Go 1.27.1、13th Gen Intel i7-1360P、WSL2 ext4，`GOMAXPROCS=1`，多协程运行在同一核上。`Claim` + `Release` 计为两次状态机/WAL 追加操作：

```text
BenchmarkClaimReleaseSingleCore-16     ~2.1-2.3M ops/s
BenchmarkClaimReleaseParallel-16       ~2.2-2.4M ops/s
BenchmarkLifecycleSingleCore-16        ~1.0-1.1M ops/s (Create+Claim+Commit)
```

复现：

```sh
go test -run '^$' -bench 'BenchmarkClaimRelease' -benchtime=2s ./...
```

`DurabilityStrict` 的确认吞吐由底层 `fdatasync` 决定，不能突破存储设备的持久化 IOPS；测试机 WSL2 ext4 上约为数万 ops/s。包内的组提交会让一个 `fdatasync` 覆盖多个并发请求，但不会把未落盘的操作提前确认。

## 约束

- 这是单进程、单 WAL 的持久化组件；跨机器共享租约需要上层分布式共识或数据库。
- 应放在支持 `flock` 和原子 `rename` 的本地文件系统上，不建议直接放在 NFS/SMB 上。
- 租约有效期由 `Store` 读取的时钟判定；所有 executor 通过同一个 `Store` 提交时，不需要依赖各自本地时钟一致。
- WAL 会持续增长。长期运行应定期调用 `Compact`，例如每小时或 WAL 超过阈值时。
