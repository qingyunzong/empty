# 事务区间锁与 WAL 恢复包

本模块使用 Go 标准库实现，不依赖第三方包。根模块路径为
`prescreen.local/ps-bd3f929951`，可直接导入以下子包：

- `intervallock`：区间边界/重叠索引、共享区间锁、独占点/区间锁、插入意图锁、
  多事务 FIFO 扫描排队、频道唤醒、上下文取消和等待图死锁破除。
- `wal`：带 magic、长度、CRC32 的预写回滚日志；记录 `Begin/Put/Delete/Commit/
  Rollback`，保存新值与旧值镜像，支持崩溃尾帧容忍、已提交重放和中断事务逆序撤销。
- `txkv`：组合上述两个包的事务型键值存储。范围扫描在事务期间持有共享区间/间隙
  锁，点写持有独占点锁并先写 WAL 旧镜像；提交先持久化 commit 并在释放锁前通知
  观察者，回滚先逆序恢复内存、持久化 rollback 标记，再统一释放事务全部锁。
- `cmd/txstress`：可独立运行的随机范围扫描与点写/删除/回滚交叉压测命令。

## 快速使用

```go
package main

import (
	"context"
	"fmt"

	"prescreen.local/ps-bd3f929951/txkv"
)

func main() {
	ctx := context.Background()
	db, err := txkv.Open("./data")
	if err != nil {
		panic(err)
	}
	defer db.Close()

	err = db.WithTx(ctx, func(tx *txkv.Tx) error {
		if err := tx.Put(ctx, "user:42", []byte("alice")); err != nil {
			return err
		}
		rows, err := tx.ScanPrefix(ctx, "user:")
		if err != nil {
			return err
		}
		for _, row := range rows {
			fmt.Printf("%s=%s\n", row.Key, row.Value)
		}
		return nil
	})
	if err != nil {
		panic(err)
	}
}
```

直接使用锁表：

```go
locks := intervallock.NewManager()
lease, err := locks.Acquire(ctx, "tx-1", intervallock.PrefixRange("order:"), intervallock.ModeShared)
if err != nil {
	return err
}
defer locks.Release(lease)
```

## 幻读与死锁防护

- `Scan` 使用 `ModeShared` 覆盖整个扫描区间，包括键之间的逻辑间隙；该锁直到
  `Tx.Commit` 或 `Tx.Rollback` 才由 `ReleaseTxn` 批量释放。
- `Put`/`Delete` 对精确键区间请求 `ModeExclusive`。任何与扫描区间重叠的点写都会
  在锁表队列中等待，因此扫描事务的结果集在其生命周期内不会被新插入键改变。
- 锁索引使用 Treap 维护区间最小起点和最大终点，查询按边界剪枝；所有锁表状态由
  同一把互斥锁保护，等待者通过带缓冲结果通道唤醒。
- 单个事务的常规负载只持有一个操作锁；`AcquireMany` 提供按区间顺序获取多锁的
  批量入口。通用多锁循环由等待图检测兜底，选择最新等待者返回
  `intervallock.ErrDeadlock`；事务收到错误后应回滚并释放锁，测试中的
  `TestDeadlockCycleIsDetectedAndBroken` 验证该恢复路径。

## WAL 回滚与重启

`txkv.Open(dir)` 先执行 `wal.RecoverDir`：

1. 完整校验并解码帧，忽略崩溃造成的不完整尾帧。
2. 对有 `Commit` 标记的事务按日志顺序重做 `Put/Delete` 新镜像。
3. 对没有终止标记的事务按逆序使用 `OldValue/OldExists` 撤销。
4. 对恢复出的中断事务补写持久化 `Rollback` 标记，避免保留在同一 WAL 中的旧中断
   记录在后续重启时覆盖较新的已提交状态。

优雅回滚时，内存撤销和 rollback 日志标记都在 `ReleaseTxn` 之前完成；等待者只会
在内存与日志状态一致后被唤醒，不会因半途回滚遗留锁而永久阻塞。

## 验证

运行全部单元测试：

```bash
GOTOOLCHAIN=local go test ./... -count=1
```

运行竞态检测：

```bash
GOTOOLCHAIN=local go test -race ./... -count=1 -timeout=10m
```

随机交叉压测内置在 `txkv/stress_test.go`，使用独立提交预言机在每次扫描后比较完整
键值集合，覆盖随机半开区间、闭区间、前缀、点查、更新、删除和 18% 回滚事务，并在
结束时断言：

- 无幻读或值不一致；
- `ActiveLocks == 0` 且 `WaitingWaiters == 0`；
- 主负载 `DeadlocksBroken == 0`。

已执行的重复验证包括：

- `go test -race ./... -count=1`：三个包及命令包全部通过。
- `go test -race ./txkv -run '^TestRandomRangePointWriteCrossStress$' -count=5`：
  五轮随机压测全部通过。
- `go run ./cmd/txstress -writers=32 -scanners=32 -iterations=200 -keys=128`：
  12,928 次锁获取/释放全部配对，结果为 `PASS: no phantom read mismatch, no leaked
  waiters, no deadlock break`。

也可以运行更轻量的冒烟压测：

```bash
GOTOOLCHAIN=local go run ./cmd/txstress -writers=8 -scanners=8 -iterations=50 -keys=32
```
