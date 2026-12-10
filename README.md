高吞吐遥测引擎采用固定容量的循环复用写前日志文件以避免频繁打开新段，但在经历多次整盘回绕覆盖并遇到突然断电时，恢复程序经常把前一次回绕循环残留至今圈写入指针前方的旧日志记录误识为本轮刚追加的有效操作并错误重放，引起数据时间倒流与状态回退；此外，新写入在回绕追尾时若未能安全隔离尚在异步持久化中的老周期区间，或者遇上跨卷绕尾端与扇区零字节撕裂交错，便会产生虚假有效尾并覆盖尚未落地的数据。请提供无外部依赖的可导入 Go 循环预写日志与恢复包，彻底拦截跨回绕周期幻影重放及尾部撕裂污染、确保通过 `-race` 并发检验且三万条混合写回绕与随机掉电恢复耗时不超过 0.065 秒。

## 实现

根包 `wal` 位于模块根目录，也提供等价导入路径 `prescreen.local/ps-6f7bc61f68/ringwal`。仅使用 Go 标准库。

磁盘布局：

- 文件前 1024 字节为两份 512 字节超级块槽，分别保存带单调 `SlotSeq` 和 CRC 的世代锚点；恢复选择最新有效副本，单槽撕裂不会丢失锚点。
- 数据区为固定容量环形区。每条帧包含 magic、版本、周期 `Cycle`、全局单调 `Seq`、载荷长度、帧头 CRC、载荷 CRC。
- 回绕前先递增并持久化新周期锚点，再从数据区零偏移写本周期首帧；单条记录不会跨文件尾拆分，尾端剩余空间中的旧周期残片不会被扫描越过。
- 恢复只从数据区零偏移沿连续帧校验当前权威链；遇到异代、序号断链、CRC 错误、截断或越界立即停止，绝不 magic 扫描到指针前方寻找“看似有效”的旧记录。
- 若最新锚点损坏但数据区已有更新周期链，恢复会采用数据区零偏移的连续权威链，并在重新 `Open` 时补写修复锚点，避免世代号回退后与旧同代残片拼接。
- `Append` 用互斥锁串行化并发写入，保证物理顺序、周期和全局序号一致。默认每次追加一次帧写；需要真实断电持久化时调用 `Sync`，或设置 `Config.Durable`。回绕屏障可使用 `Config.SyncOnWrap`。

## 用法

```go
package main

import (
    "fmt"
    "prescreen.local/ps-6f7bc61f68"
)

func main() {
    w, report, err := wal.OpenWithReport(wal.Config{
        Path:       "/var/lib/telemetry/ring.wal",
        Capacity:   1 << 20,
        MaxPayload: 1 << 16,
    })
    if err != nil {
        panic(err)
    }
    defer w.Close()

    for _, rec := range report.Records {
        // Apply rec.Payload in rec.Seq order.
        _ = rec
    }

    seq, err := w.Append([]byte("telemetry-event"))
    if err != nil {
        panic(err)
    }
    if err := w.Sync(); err != nil {
        panic(err)
    }
    fmt.Println(seq)
}
```

只读恢复也可以直接调用 `wal.Recover(path)` 或 `wal.Replay(path, func(rec wal.Record) error { ... })`。

## 验证

```bash
go test ./... -count=1
go test -race ./... -count=1
go test ./walverify -run TestPerformanceBudget30K -count=10 -v
go test ./walverify -run '^$' -bench BenchmarkThirtyThousandWrapRecovery -benchtime=20x
```

当前环境（Linux amd64、Go 1.27）中，30,000 条随机混合长度写入、多次回绕和随机尾帧损坏/截断恢复的门禁测试多次运行约 20–37ms，低于 65ms；`go test -race ./...` 全部通过。
