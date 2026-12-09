# expiryguard

面向带 TTL、自动清理和分层版本的本地键值引擎的崩溃安全衔接包。模块只使用 Go 标准库，Go 版本声明为 1.22。

## 解决的问题

后台批量物理剔除过期版本时，清理 WAL、层级段文件和 `manifest.json` 可能在任意中间节点崩溃。若恢复时只信任尚未同步的层级清单，清单中仍引用的历史旧值可能跨过层级遮挡边界，被并发点查重新读出。

本实现把“清理决策”做成持久因果事件，并让恢复流程先重建精确版本围栏、再幂等清扫物理层和清单，最后才开放点查。

## 包结构

- `barrier`：单调逻辑戳、可从持久高水位恢复的逻辑屏障、可取消的 `Wait/Advance` 围栏。
- `cleanuplog`：长度前缀 + CRC32 帧的追加式清理日志；每条记录 `fsync`，打开时截断撕裂尾并恢复序号。
- `sweep`：清理日志与层级清单之间的崩溃清扫协调器；维护精确 `(key, version)` 围栏、原子 manifest、幂等物理回收和完成记录。
- `expiryguard`：可直接导入的 TTL KV 引擎，组合上述组件，提供 `Put`、`PutWithExpiry`、`Get`、`GetEntry`、`Snapshot`、`Cleanup`、`Delete`、`Close`。

## 核心顺序

1. 清理线程在引擎写锁内选出精确过期版本，按 key/version 排序并分批。
2. `cleanuplog.Append(KindBatch)` 分配单调 `Seq`、编码、CRC 校验并 `fsync`。该记录一旦落盘就是不可撤销的清理决策。
3. `sweep.Coordinator` 立即推进逻辑屏障，并通过 `SegmentStore.ReclaimItems` 流式重写受影响分层段：临时文件、`fsync`、原子 `rename`、目录 `fsync`；未命中的批次不修改原段。
4. `Manifest.ApplyReclaim` 删除精确引用、合并新层元数据、记录 `AppliedBatches`，通过临时文件 + `rename` + 目录 fsync 原子替换 `manifest.json`。
5. 追加 `KindCompleted` 完成记录。崩溃在任意一步后，下次 `Open` 的 `Reconcile` 都会重放日志并幂等补齐。
6. 恢复时先从所有 `KindBatch` 构建 `Fence`，执行清扫，再扫描段文件重建索引；点查同时检查 TTL 和精确围栏。版本号高水位还会从清理日志中的已回收版本恢复，杜绝版本号复用导致新值被旧围栏误遮。

## 快速使用

```go
package main

import (
	"context"
	"fmt"
	"time"

	"prescreen.local/ps-28ebbc6b6b/expiryguard"
)

func main() {
	db, err := expiryguard.Open(expiryguard.Options{Dir: "./data"})
	if err != nil {
		panic(err)
	}
	defer db.Close()

	if _, err := db.Put("user:42", []byte("active"), 30*time.Second); err != nil {
		panic(err)
	}

	value, err := db.Get("user:42")
	if err != nil {
		panic(err)
	}
	fmt.Println(string(value))

	report, err := db.Cleanup(context.Background())
	if err != nil {
		panic(err)
	}
	fmt.Printf("cleaned batches=%d versions=%d\n", report.Batches, report.ItemsRemoved)
}
```

也可以单独使用下层包：

```go
import (
	"prescreen.local/ps-28ebbc6b6b/barrier"
	"prescreen.local/ps-28ebbc6b6b/cleanuplog"
	"prescreen.local/ps-28ebbc6b6b/sweep"
)
```

## 持久化目录

```text
<Dir>/
  engine.lock          # flock 单进程锁，进程崩溃后由内核释放
  cleanup.log          # 因果清理决策与完成记录
  manifest.json        # 原子更新的层级版本清单
  crash-refs.json      # 仅崩溃测试 helper 使用
  segments/
    L0-0000000001.seg  # 长度前缀 + CRC 版本帧
    L0-0000000002.seg  # 达到记录数/字节阈值后轮换
    .reclaim-*.tmp     # 原子重写临时文件，正常路径会 rename 或清理
```

## 验证

```bash
gofmt -w barrier cleanuplog sweep expiryguard
go vet ./...
go test ./... -count=1
go test -race ./... -count=1

# 放大高频冲突压测（默认约 4k 次写入；SCALE=3 约 3.7 万次写入）
GUARD_STRESS_SCALE=3 go test -race ./expiryguard \
  -run '^TestConcurrentExpiryConflictZeroResurrection$' -count=1 -v

# 单独运行真实子进程崩溃中间态测试
go test ./expiryguard -run '^TestCrashRestartIntermediateStates$' -count=1 -v
```

崩溃测试通过 `os.Executable()` 启动测试二进制 helper，分别构造：

- `log_ahead`：清理批次已 fsync，段和 manifest 尚未更新；
- `physical_removed_manifest_stale`：物理段已重写，manifest 仍含旧引用且无完成记录；
- `manifest_applied_completion_missing`：manifest 已原子提交，但完成记录尚未追加。

父进程随后执行新的 `Open`、多轮 `Close/Open`、并发点查和原始段扫描，断言所有 `OLD-RESURRECT-*` 标记物理消失，且每个键的最终值等于并发写入中最高成功版本。

## 正确性边界

- 清理因果顺序由 `cleanup.log` 的单调 `Seq` 定义，不依赖墙上时钟回拨来重排清理事件。
- TTL 判定使用绝对到期时间；已经进入持久清理批次的版本由精确围栏永久遮蔽，不受时钟或 stale manifest 影响。
- 所有恢复和清扫操作幂等；重复执行不会重复删除或破坏存活版本。
- 进程级 `flock` 阻止两个引擎实例同时写同一目录；测试中的“重启”通过关闭/重新打开或子进程退出模拟。
