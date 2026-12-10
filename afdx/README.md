# AFDX Virtual-Link Streaming Codec

`package afdx` 是一个零外部依赖、可直接导入的 Go 包，用于航电地面综合测试台
持续记录/转发的封装 ARINC 664（AFDX）虚拟链路字节流。它提供：

- 固定前缀、版本、16 位 VLID、8 位 AFDX 序列号、冗余通道和变长载荷的编解码；
- 按 VLID + 序列号的双网冗余去重与有界滑动窗口；
- AFDX 序列号语义（`0` 为复位，正常序列 `1..255`，合法回绕 `255 -> 1`）；
- 任意分片（整块、随机切分、逐字节）等价的流式解析和稳定绝对偏移；
- 畸形前缀、VLID 越界、长度越界、非法通道、非法回绕、截断帧的确定性拒绝；
- 固定大小状态表和可配置内存预算，不随流量或去重窗口溢出而增长；
- 畸形对抗、分片等价、随机属性、并发竞态和性能基准测试。

导入路径：

```go
import "prescreen.local/ps-675d8b6a85/afdx"
```

## 线格式

每条记录为大端字节流：

| 偏移 | 长度 | 字段 | 说明 |
| ---: | ---: | --- | --- |
| 0 | 4 | prefix | 固定 ASCII `AFDX` |
| 4 | 1 | version | 当前为 `1` |
| 5 | 1 | flags | 保留，必须为 `0` |
| 6 | 2 | VLID | 虚拟链路标识，`uint16` |
| 8 | 1 | sequence | AFDX 序列号 |
| 9 | 1 | channel | `0=A`，`1=B` |
| 10 | 2 | payloadLength | 航电载荷长度，`uint16` |
| 12 | N | payload | 变长航电载荷 |

默认配置只接受 `payloadLength <= 1500`、`VLID <= 65535`、去重窗口 32。
这些限制均可通过 Option 调整；构造时会校验固定状态与待解析缓冲是否满足
`MaxMemory`。

## 批量/分片流式用法

```go
decoder, err := afdx.NewStreamDecoder(
    afdx.WithMaxMemory(4 << 20),
    afdx.WithMaxPayload(1500),
    afdx.WithDedupWindow(32),
)
if err != nil {
    log.Fatal(err)
}

// chunk 可以是一次 read、任意随机切片，甚至单字节。
records := decoder.Feed(chunk)
records = append(records, decoder.Flush()...)

for _, record := range records {
    if record.Err != nil {
        var decodeErr *afdx.DecodeError
        if errors.As(record.Err, &decodeErr) {
            log.Printf("reject %s at offset %d: %v",
                decodeErr.Kind, decodeErr.Offset, decodeErr)
        }
        continue
    }

    if frame, ok := record.AcceptedFrame(); ok {
        // frame.VLID, frame.Sequence, frame.Channel, frame.Payload
        _ = frame
    }
    // record.Dedup.Reason == afdx.DedupDuplicate 表示双网重复副本。
}
```

所有 `Feed` 输入按调用顺序拼接成逻辑连续流；`Record.Offset` 始终是该记录候选
在连续流中的绝对字节偏移。因此同一段字节按整块、随机切分或逐字节输入后，
记录顺序、载荷、去重结论和拒绝位置一致。

## `io.Reader` 用法

```go
decoder, err := afdx.NewDecoder(reader)
if err != nil {
    log.Fatal(err)
}

for {
    record, err := decoder.Next()
    if errors.Is(err, io.EOF) {
        break
    }
    if err != nil {
        return err // 底层 Reader 错误
    }
    if record.Err != nil {
        // 解析/状态拒绝；decoder 已推进到下一候选，可继续 Next。
        continue
    }
    // 使用 record.Frame 与 record.Dedup。
}
```

`Decoder.Decode()` 是只返回完整帧的便捷方法；解析错误以 `*DecodeError` 返回，
调用方可以继续调用以处理后续记录。

## 双网与多路并发

- 每条独立字节流使用一个 `StreamDecoder`；多个 VL 的解码可直接并发。
- 若 A/B 两路网络分别读取并希望共享同一个冗余判定，可创建一个
  `*afdx.Deduper`，再通过 `afdx.WithDeduper(deduper)` 注入多个解码器。
- `Deduper` 内部带锁，`Accept` 原子完成去重和序列号状态更新。
- 去重表按 VLID 固定分配环形窗口；窗口满后覆盖最旧序列号，不使用无界 map，
  因此“窗口溢出”不会导致内存持续增长。

```go
deduper, _ := afdx.NewDeduper(32, 1023) // VLID 0..1023
decoderA, _ := afdx.NewStreamDecoder(afdx.WithDeduper(deduper))
decoderB, _ := afdx.NewStreamDecoder(afdx.WithDeduper(deduper))
```

## 序列号策略

默认 `SequenceAFDX`：

- 首个观测序列号建立基线；
- `1..254` 的正常后继为 `previous + 1`；
- `255 -> 1` 为合法回绕；
- `SN=0` 按 AFDX 复位标记处理，随后期望 `1`；
- `255 -> 2` 等错误回绕状态分类为 `SequenceIllegalWrap`，严格模式下生成
  `KindIllegalSequence` 拒绝记录；
- 普通跳号（例如丢帧导致 `1 -> 5`）仍交付帧，并在 `Record.Sequence` 中报告
  `SequenceGap`。

也可使用 `afdx.WithSequencePolicy(afdx.SequenceMod256)` 选择普通
`0..255` 模 256 语义，或 `SequenceAny` 仅观测不拒绝。

## 内存边界

默认配置下，去重表为 `65536 * (window + meta)` 量级；默认窗口 32 时约
2.49 MiB，加上最大 1500 字节载荷的待解析缓冲，仍低于 4 MiB。

- `StreamDecoder.MemoryUsage()` 返回解码器持续拥有的固定表和 pending 容量；
- `StreamDecoder.MemoryLimit()` 返回生效预算；
- 构造时若估算的固定状态超过 `MaxMemory`，返回包装 `ErrMemoryLimit` 的错误；
- 返回给调用方的 `Frame.Payload` 已复制，不归解码器保留。

## 测试与基准

```bash
go test ./afdx -count=1
go test -race ./... -count=1
go test ./afdx -run '^$' -bench 'BenchmarkStreamDecoder_MixedChunked4KiB' -benchtime=2s
GOMAXPROCS=1 go test ./afdx -run '^$' \
  -bench 'BenchmarkStreamDecoder_MixedChunked4KiB' -benchtime=2s
```

测试覆盖：

- `afdx/afdx_test.go`：往返、畸形对抗、已知偏移、分片等价、Reader 等价、
  随机混合流属性、AFDX 回绕/复位、去重窗口溢出、并发 VL、共享双网去重、
  默认 4 MiB 预算和随机字节零恐慌；
- `afdx/bench_test.go`：4 KiB 分块混合合法/畸形流、整块流、编码和解码基准，
  并报告 `frames_per_sec`。
