# sctp — RFC 4960 SCTP 分组与 Chunk 流式编解码校验包

`prescreen.local/ps-f87300df05/sctp` 是面向实时数据通道网关的纯标准库
Go 包，覆盖 RFC 4960 SCTP 公共头、全量 Chunk（含未知类型透传）、SACK 等
常见嵌套结构，以及可在任意分片字节流上工作的长度前缀帧编解码器。

## 安全边界

- **CRC-32C 校验**：默认按 RFC 4960 §6.8 重算 Castagnoli 校验和，校验字段
  按零值参与计算；篡改载荷或校验字段均返回 `ErrChecksumMismatch`。
- **Chunk 边界**：所有 Chunk Length 均校验 `< 4`、超出父缓冲区、以及 4 字节
  对齐填充越界，分别返回 `ErrChunkLengthTooSmall`、`ErrChunkLengthOverflow`、
  `ErrChunkPaddingOverflow`，解析前不会发生越界切片。
- **SACK 深度校验**：Gap Ack Block 与 Duplicate TSN 计数先按父 Chunk 边界做
  整数运算校验，再实例化切片；虚高计数返回
  `ErrSACKGapBlocksOverflow` / `ErrSACKDuplicateTSNOverflow`，尾部残留返回
  `ErrSACKTrailingBytes`。
- **零恐慌**：所有公开解码/解析入口均 `defer recover`，意外 panic 转换为
  `ErrPanic` 包装错误；fuzz 持续验证畸形输入不崩溃。
- **并发安全**：无状态函数可并发调用；`FrameDecoder` / `FrameEncoder` 内部
  以互斥锁（读路径配合 `sync.Cond`）保护，`-race` 下验证通过。
- **任意分片等价**：`FrameDecoder.Write` 接受任意切分，输出包序列与
  `FrameEncoder` 输入严格一致；帧长度前缀在完整前缀可用时即做上下界校验，
  防止恶意长度驱动无界缓冲。

## 快速开始

```go
import "prescreen.local/ps-f87300df05/sctp"

// 编码
raw, err := sctp.MarshalPacket(
    sctp.Header{SourcePort: 5000, DestinationPort: 6000, VerificationTag: 1},
    []sctp.Chunk{data.Chunk(0x03), sackChunk},
)

// 完整数据报解码（自动校验 CRC-32C，Chunk 值拷贝归属 Packet）
packet, err := sctp.DecodePacket(raw)

// 零分配热路径：不拷贝，回调内 Chunk 别名指向入参缓冲区
header, err := sctp.WalkPacket(raw, true, func(index int, c sctp.Chunk) error {
    if c.Type == sctp.ChunkSack {
        parsed, err := sctp.ParseSACK(c)
        _ = parsed
        return err
    }
    return nil
})

// 任意分片字节流
decoder := sctp.NewFrameDecoder(sctp.WithMaxFrameSize(64 * 1024))
_, _ = decoder.Write(fragmentA)
_, _ = decoder.Write(fragmentB)
for {
    pkt, err := decoder.Next() // 非阻塞；也可用 Read 阻塞等待
    if errors.Is(err, sctp.ErrNoPacket) { break }
    if err != nil { return err }
    handle(pkt)
}
```

## 能力清单

- 公共头：`Header`、`DecodePacket`、`DecodePacketConfig`、`WalkPacket`、
  `MarshalPacket`、`Checksum`、`VerifyChecksum`。
- Chunk：全类型常量与 `ChunkType.String()`、`IterateChunks`、
  `MarshalChunks`、`Chunk.Marshal`、`NewChunk`。
- 类型化载荷：`ParseSACK` / `SACK.Marshal`、`ParseDATA`、`ParseINIT`、
  `IterateParameters`（INIT/ERROR 等 TLV 与 ERROR Cause 同布局）。
- 流式帧：`FrameEncoder`（`Encode` / `Write(io.Writer, ...)`）与
  `FrameDecoder`（`Write` / 非阻塞 `Next` / 阻塞 `Read` / `Close` /
  `Buffered`），`WithMaxFrameSize` 限制单帧上限（默认 1 MiB）。

## 测试与性能

- `go test ./...`：单元与示例测试；`go test -race ./sctp/`：竞态检测。
- `go test -fuzz=FuzzDecodePacketNoPanic -fuzztime=30s ./sctp/` 等三个 fuzz
  目标验证零恐慌。
- `go test -bench=. ./sctp/`：参考机（i7-1360P，`GOMAXPROCS=1`）
  `BenchmarkDecodePacket` 约 145–170 ns/op，即单核约 **590 万–690 万包/秒**，
  高于 65 万包/秒目标一个数量级；零分配 `WalkPacket` 约 96–103 ns/op。
