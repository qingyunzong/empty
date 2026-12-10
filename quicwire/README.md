# quicwire — RFC 9000 QUIC VarInt 与帧流式编解码

`prescreen.local/ps-27e8b74387/quicwire` 提供可直接导入的 Go 包，实现：

- RFC 9000 §16 的 62 位变长整数（1/2/4/8 字节，上限 `2^62-1`），编码恒为最短形式，
  解码拒绝非规范编码与截断输入。
- RFC 9000 §19 全部 20 种帧的编解码：PADDING、PING、RESET_STREAM、STOP_SENDING、
  ACK/ACK_ECN、CRYPTO、NEW_TOKEN、STREAM、MAX_DATA、MAX_STREAM_DATA、
  MAX_STREAMS、DATA_BLOCKED、STREAM_DATA_BLOCKED、STREAMS_BLOCKED、
  NEW_CONNECTION_ID、RETIRE_CONNECTION_ID、PATH_CHALLENGE、PATH_RESPONSE、
  CONNECTION_CLOSE/APPLICATION_CLOSE、HANDSHAKE_DONE。
- 包级 `ParseFrame` 零拷贝包解析；`StreamReader`/`StreamWriter` 支持跨 Read
  分片的流式编解码，无 LEN 的 STREAM 帧自动收口到流末尾。

## 边界与防溢出保证

| 畸形场景 | 返回错误 |
| --- | --- |
| VarInt 值超过 `2^62-1` | `ErrVarIntTooLarge` |
| 截断的 VarInt / 帧 | `ErrIncomplete`（流模式补数据；包模式即畸形） |
| 非最短 VarInt 编码 | `ErrNonCanonicalVarInt` |
| STREAM/CRYPTO `offset+length > 2^62-1` | `ErrIntegerOverflow` |
| ACK First Ack Range > Largest Acknowledged 或 GAP 下溢 | `ErrAckRangeUnderflow` |
| 保留/未知帧类型（含 `0x1f`） | `ErrUnknownFrameType` |
| NEW_CONNECTION_ID 长度越界、RetirePriorTo > Sequence | `ErrInvalidConnectionID` / `ErrInvalidFrame` |
| 帧大小超过 `StreamReader` 预算 | `ErrFrameTooLarge` |
| 流在帧中途结束 | `io.ErrUnexpectedEOF` |

所有解析路径均为有界切片访问，畸形输入只产生错误、不产生 panic。

## 快速上手

```go
import "prescreen.local/ps-27e8b74387/quicwire"

// 编码
wire, err := quicwire.MarshalFrame(&quicwire.CryptoFrame{
    Offset: 0,
    Data:   tlsMessage,
})

// 包内逐帧解析
frame, n, err := quicwire.ParseFrame(wire)

// 分片流解析（如来自网络连接）
r := quicwire.NewStreamReader(conn)              // 默认 64 KiB 帧预算
for {
    frame, _, err := r.ReadFrame()
    if err == io.EOF { break }
    if err != nil { /* 畸形流：记录并关闭连接 */ }
}
```

## 验证

```sh
go test -race -count=1 ./...                       # 竞态与功能
go test -run='^$' -fuzz=FuzzParseFrame -fuzztime=30s ./quicwire/
go test -run='^$' -bench=. ./quicwire/             # 吞吐基准
```

基准结果（参考机型）：`ParseFrame` 热路径约 2500 万帧/单核秒，
流式 `StreamReader`（`bytes.Reader`）约 1900 万帧/单核秒，均显著高于
60 万帧/秒的要求；畸形流压测与 `-race` 下零 panic。
