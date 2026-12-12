# tsrange

`tsrange` 是一个可被时序指标服务直接导入的 Go 持久化时序区间存储包。它面向千万级单调时间戳与实体标识的并发追加场景，提供：

- 多协程安全的 `Append` / `AppendSync` 追加写入。
- `[Start, End)`、闭区间和按 `EntityID` 过滤的时间范围查询。
- 每 64 条记录一个稀疏时间/偏移索引；查询只读取候选分组，复杂度约为 `O(log(N/64) + K + 64)`。
- 逐帧 CRC64 校验、帧头长度保护和启动扫描恢复。任意尾部截断、撕裂或单比特翻转都会使扫描停在第一个坏帧，并将文件安全截断到最后一个完整记录边界。
- 无外部依赖，仅使用 Go 标准库。

## 导入

当前模块根包即为 `tsrange`：

```go
import "prescreen.local/ps-6374a9043f"
```

包名是 `tsrange`，因此通常写成：

```go
import tsrange "prescreen.local/ps-6374a9043f"
```

## 快速使用

```go
package main

import (
	"fmt"

	tsrange "prescreen.local/ps-6374a9043f"
)

func main() {
	store, err := tsrange.Open(tsrange.Options{
		Dir:               "/var/lib/metric-service/tsrange",
		FileName:          "tsrange.log",
		CheckpointRecords: 64,
	})
	if err != nil {
		panic(err)
	}
	defer store.Close()

	seq, err := store.Append(tsrange.Record{
		Timestamp: 1_765_000_000_000, // 调用方定义的时间单位，通常为 Unix 毫秒/纳秒或单调序号
		EntityID:  "host-001",
		Value:     42.5,
	})
	if err != nil {
		panic(err)
	}
	fmt.Println("appended sequence", seq)

	start := int64(1_765_000_000_000)
	end := start + 1_000

	// 半开区间 [start, end)
	rows, err := store.QueryRange(start, end)
	if err != nil {
		panic(err)
	}
	for _, row := range rows {
		fmt.Printf("%d %s %v\n", row.Timestamp, row.EntityID, row.Value)
	}

	// 闭区间
	closed, err := store.QueryRangeInclusive(start, end)
	if err != nil {
		panic(err)
	}
	_ = closed

	// 只查询某个实体
	entityRows, err := store.QueryEntityRange("host-001", start, end)
	if err != nil {
		panic(err)
	}
	_ = entityRows
}
```

需要每条写入都落盘时使用 `AppendSync`，或在写入后调用 `Store.Sync`。普通 `Append` 的帧已通过 `write` 进入操作系统页缓存，可承受进程异常退出；`AppendSync` 额外执行 `fsync`，可承受更强的掉电场景。

## 存储格式与恢复

日志文件由连续帧组成。每帧布局为：

```text
| magic "TSR1" | version | flags | header length | payload length |
| sequence uint64 | timestamp int64 | header CRC64 |
| compact Record payload | frame CRC64 |
```

Record payload 使用大端编码：

```text
timestamp int64 | entity_id_length uint16 | entity_id bytes | value float64 bits
```

启动时 `Open` 会从偏移 0 顺序扫描：

1. 校验 magic、版本、固定帧头长度、payload 长度范围和帧头 CRC64。
2. 检查声明的整帧是否仍在文件范围内。
3. 校验 payload 与帧头组成的整帧 CRC64。
4. 仅在全部校验通过后推进到下一帧，并重建稀疏索引。
5. 遇到第一个不完整或损坏帧时，以该帧起始偏移作为安全截断点，调用 `Truncate` 并 `Sync`。

因此损坏帧及其后的不可信后缀会被丢弃，保留的前缀全部是已验证完整记录。恢复结果可通过 `Store.Stats().Recovery` 查看 `ValidRecords`、`ValidBytes`、`TruncatedBytes`、`CorruptOffset` 和 `Reason`。

快速索引路径要求提交顺序中的 `Timestamp` 非递减，这与题目给出的千万级单调时间戳负载一致。若检测到乱序追加，`Query` 会自动回退到全量扫描并按时间排序，保证结果正确；此时不再具有单调负载下的索引性能特征。

## 并发模型

- `Append` 使用提交互斥锁串行化帧编码、偏移推进和索引追加；多个 goroutine 可并发调用。
- 查询使用 `sync.RWMutex` 读锁，可并发执行；查询期间不会修改已提交帧或既有索引项。
- `Close` 与写入/查询互斥，关闭后所有操作返回 `tsrange.ErrClosed`。
- 一个数据目录同时只应由一个 `Store` 实例打开；多进程互斥锁不在本包范围内。

## 验证

基础测试、竞态检测和恢复模糊测试：

```bash
gofmt -w *.go
go vet ./...
go test ./... -count=1
go test -race ./... -count=1
go test -run='^$' -fuzz='^FuzzOpenRepairNoPanic$' -fuzztime=20s .
```

测试包含：

- 1000 条顺序记录的半开/闭区间、实体过滤和重开查询。
- 16 个写协程与 8 个读协程并发，校验记录总数和实体唯一性。
- 对 1000 帧日志执行随机长度截断、300 次随机单字节翻转。
- 对中间帧的 payload、长度字段、帧头 CRC、帧 CRC 和半帧截断做定点验证。
- 随机字节模糊打开，确保无 panic、越界或查询计数不一致。

千万级验收测试默认跳过，避免普通 `go test` 生成大文件。执行：

```bash
TSTRANGE_PERF_10M=1 go test -run '^TestPerformance10M$' -v -count=1 -timeout=30m .
```

该测试写入 10,000,000 条记录（实体 ID 为 `entity-0000` 至 `entity-0999`，单条 payload 29 字节，日志文件 770,000,000 字节），执行 200 次预热和 2000 次随机 1000 条范围查询，并在关闭重开后再测 500 次。

本机（Intel Core i7-1360P、16 核、Go 1.27、热页缓存）最近一次实测：

```text
append: 9.7s 左右，约 87万-103万 records/s
index entries: 156,250
index capacity: 2,957,312 bytes
index overhead: 1.02% of payload, 0.38% of log file
warm query P99: 338.787us（另一次固定数据集万次样本 P99 = 277.4us）
post-recovery query P99: 244.37us-405.405us
```

所有上述 P99 均低于 500µs，索引开销均低于 4%。延迟会随磁盘冷热、CPU 负载和 Go 调度变化；验收测试本身会在 P99 超过 500µs 或索引比例超过 4% 时失败。

## 代码结构

- `record.go`：`Record` 与紧凑二进制编解码。
- `frame.go`：帧布局、CRC64 与帧头解析。
- `index.go`：稀疏索引和区间边界二分。
- `recovery.go`：顺序校验、损坏定位与恢复报告。
- `store.go`：`Open`、并发追加、查询、统计和缓冲池。
- `*_test.go`：功能、并发、恢复、模糊和千万级验收测试。
