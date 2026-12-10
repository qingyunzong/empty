# framecodec

`framecodec` 是用于广域骨干汇聚网探针的 Go 流式编解码包，覆盖：

- RFC 2427/2684 Frame Relay 封装：2/3/4 字节 Q.922 地址、EA 终止、1/2 字节控制字段、Pad、NLPID 与 5 字节 SNAP 头。
- RFC 2684 AAL5 CPCS-PDU：48 字节信元对齐、尾部 8 字节拖车、16-bit Length、Padding 与 CRC-32。
- 严格边界校验：地址扫描最多 4 字节；AAL5 在建立任何 Payload 切片前先校验 `Length`、Padding 和总包大小。
- 单包上限 `8 MiB`，全部解码热路径零分配。
- `StreamDecoder` 支持任意字节切分；解码函数无共享可变状态，已通过 `go test -race`。

## 导入

```go
import wire "prescreen.local/ps-979f2c73e2"
```

## 单包解码

```go
frame, err := wire.DecodeFrameRelay(packet)
if err != nil {
    // 地址过长、EA 缺失、控制/填充/NLPID/SNAP 越界等
}

fmt.Printf("DLCI=%d NLPID=%#x payload=%d\n",
    frame.Address.DLCI, frame.NLPID, len(frame.Payload))

pdu, err := wire.DecodeAAL5(aal5Packet)
if err != nil {
    // 未按 48 字节对齐、Length 越界、Padding 越界或 CRC 错误
}

fmt.Printf("length=%d padding=%d\n",
    pdu.Trailer.Length, len(pdu.Padding))
```

返回的 `Payload`、`Address.Bytes`、`Control` 等切片引用调用方输入，不复制数据。输入缓冲被复用前应自行复制。

## 流式切分

Frame Relay 原始字节流本身没有帧尾标志，因此探针必须在抓包元数据给出的包边界调用
`FinishFrameRelay` 或 `FinishAAL5`。同一包的字节可以任意拆分到多次 `Feed`/`Write`，
结果与一次写入完全相同。

```go
stream := wire.NewStreamDecoder()

for _, chunk := range capturedChunks {
    if err := stream.Feed(chunk); err != nil {
        // ErrPacketTooLarge 等
    }
}

frame, err := stream.FinishFrameRelay()
```

`Feed` 会复制字节，完成后返回的包已从流缓冲脱离，后续 `Feed` 不会改写已返回的切片。

## 编码

```go
frame, err := wire.EncodeFrameRelaySNAP(
    dlci,
    [3]byte{0x00, 0x80, 0xC2},
    0x0001,
    payload,
)

pdu, err := wire.EncodeAAL5(payload)
```

`EncodeFrameRelay` 生成标准 UI 帧：2 字节地址、`0x03` 控制、零 Pad、指定 NLPID。
`EncodeAAL5` 自动补齐至 48 字节倍数并计算拖车 Length 与 CRC-32。

## 边界与错误

主要哨兵错误可用 `errors.Is` 判断：

- `ErrAddressTooLong`：前 4 个地址字节均无 `EA=1`；不会尝试读取第 5 字节。
- `ErrAddressTooShort`、`ErrTruncated`：地址不足 2 字节或包在任一头部字段中间结束。
- `ErrBadPad`、`ErrBadSNAP`：Pad 非零或 SNAP 不足 5 字节。
- `ErrAAL5Alignment`：输入不是正数且为 48 的整数倍。
- `ErrAAL5Length`：拖车 Length 大于 `len(pdu)-8`，在切片前拒绝。
- `ErrAAL5Padding`：Padding 超过 RFC 允许的 47 字节。
- `ErrAAL5CRC`：CRC-32 不匹配；需要跳过校验时使用
  `DecodeAAL5WithOptions(pdu, AAL5Options{SkipCRC: true})`。
- `ErrPacketTooLarge`：包超过 `MaxPacketSize`（8 MiB）。

## 验证

```bash
go test ./...
go test -race ./...
go vet ./...
go test -run '^$' -bench 'BenchmarkDecode' -benchtime=3s -cpu=1
```

本机单核实测（Intel i7-1360P，Go 1.27）：

```text
BenchmarkDecodeFrameRelay   31.72 ns/op   2332.89 MB/s   0 allocs/op
BenchmarkDecodeAAL5         41.59 ns/op   2308.25 MB/s   0 allocs/op
```

对应约 3150 万帧/秒和 2400 万帧/秒，高于 40 万帧/秒的预算。实际吞吐取决于
抓包环境、帧长与 CRC 校验；超过 8 MiB 的单包会在拷贝或切片前拒绝。
