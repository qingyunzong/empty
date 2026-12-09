# OPC UA Binary 帧编解码校验库（Go）

面向工业互联网协议代理的 OPC UA Binary TCP 分块流（OPC 10000-6 UACP/UASC
MessageChunk）帧层实现。纯 Go 标准库、无第三方依赖，可直接导入现有 Go 代理工程：

```go
import "prescreen.local/ps-12cf95698b/opcua/frame"
```

## 解决的问题

- `MessageType[3]` 与 `IsFinal`（`C`/`F`/`A`）违法组合导致代理状态机错乱。
- 小端 `MessageSize` 小于 8 字节头长，或超过 HEL/ACK 协商的缓冲区限值，引发越界/内存膨胀。
- HEL/ACK/ERR/MSG/OPN/CLO 荷载边界、`SecureChannelId` 与 OPN 非对称安全扩展头的
  长度前缀（String/ByteString）越界。
- 最终帧/中止帧（`F`/`A`）序列号乱序、缺口、重复，导致重组器永久等待、通道阻塞。
- 流式读取任意随机切片、多协程共享编解码器时的往返一致性与数据竞争。

## 规范校验矩阵

| MessageType | 允许的 IsFinal | 帧最小 MessageSize | 结构与边界校验 |
| --- | --- | --- | --- |
| `HEL` | 仅 `F` | 32 | 5×UInt32 + `EndpointUrl` Int32 长度前缀；URL 默认 ≤4096；拒绝负长度（-1 为空值除外）、越界、超长与尾部字节 |
| `ACK` | 仅 `F` | 28（精确） | 5×UInt32，必须恰好 28 字节 |
| `ERR` | 仅 `F` | 20 | ProtocolVersion + ErrorCode + Reason；Reason 默认 ≤4096 |
| `MSG` | `C`/`F`/`A` | 24（`A` 为 32） | `SecureChannelId` + SequenceHeader(SeqNo/RequestId) + SecurityTokenId；`A` 额外解析中止体 `Error UInt32 + Reason(≤4096)` |
| `OPN` | 仅 `F` | 32 | 安全通道头 + 非对称扩展头：`SecurityPolicyUri`、`SenderCertificate`、`ReceiverCertificateThumbprint` 三个长度前缀逐项边界校验 |
| `CLO` | 仅 `F` | 24 | 安全通道头 + SecurityTokenId，其余为不透明荷载 |

通用规则：

- `MessageSize` 为从 `MessageType` 起算的整帧长度（含 8 字节头），小端 UInt32。
- `MessageSize < 8` → `ErrMessageSizeTooSmall`；`> Limits.MaxFrameSize` →
  `ErrMessageSizeTooLarge`（建议设置为协商到的对端接收缓冲区）。
- 缓冲区协商：`Negotiation` 记录 HEL/ACK，按角色推导入站帧上限
  （服务端 `min(ACK.RecvBuffer, HEL.SendBuffer)`，客户端 `min(HEL.RecvBuffer, ACK.SendBuffer)`），
  并校验 ACK/HEL 缓冲区交叉约束与协议版本。
- 序列号按方向独立、逐片严格连续（UInt32 自然回绕 `0xFFFFFFFF → 0`）；
  不一致立即返回 `*SequenceError`，不阻塞。
- 重组器校验同一消息的 `RequestId` 一致性、`MaxChunkCount` 与重组总尺寸 `MaxMessageSize`；
  `A` 中止会清空半成品并返回 `*AbortError`，会话可继续处理后续帧。

## 快速使用

### 1. 单帧编解码（无状态、可并发共享）

```go
limits := frame.DefaultLimits().WithFrameCap(65536) // 应用协商缓冲区
codec := frame.NewCodec(limits)

f := frame.NewDataChunk(7, frame.SequenceHeader{SequenceNumber: 10, RequestID: 42},
    1001, true, []byte("service-bytes"))
wire, err := codec.Append(nil, f) // 自动填充 MessageSize 并再次校验组合/限值
if err != nil { /* 违规帧，拒绝 */ }

got, n, err := codec.Decode(wire) // n == len(wire)
_ = n
```

### 2. 流式读取（容忍任意字节切片）

```go
rd := frame.NewReader(conn, limits) // conn 可为 net.Conn / bytes.Reader / 随机切片源
for {
    f, err := rd.Next()
    if errors.Is(err, io.EOF) { break }
    if err != nil {
        // 组合违法 / 尺寸超限 / 长度越界 / 截断：代理应关闭或重置通道
        return err
    }
    // f 为独立副本，可长期持有
    _ = f
}
```

### 3. 序列号重组与代理读循环（防阻塞）

```go
sess := frame.NewSession(conn, limits, 0 /* channelID 0=不钉选 */)
err := sess.Run(ctx, func(ev frame.Event) error {
    switch ev.Kind {
    case frame.EventControl: // HEL/ACK/ERR
    case frame.EventOpenChannel, frame.EventCloseChannel:
    case frame.EventMessage: // 已按 C...F 拼接完成
        handleMessage(ev.Message)
    case frame.EventAbort:   // 中止帧，携带 Code/Reason，重组状态已重置
    }
    return nil
})
// 返回 *frame.SequenceError 表示最终/中止帧序列号乱序等，立即失败而非等待
```

### 4. 并发复用

- `*frame.Codec` 不可变、无状态，可被任意多 goroutine 共享；`Append`/`Decode` 只操作调用方缓冲。
- 共享 `io.Writer` 时使用 `frame.NewWriter(w, limits)`，内部互斥 + 复用 scratch，
  `WriteFrame` 串行化整帧写入。
- 每个连接方向使用独立的 `frame.Reader` + `frame.Assembler`（单读协程模型）；
  `Assembler` 自身亦带互斥，可安全共享。

## 包结构

```
opcua/frame/
  frame.go        常量、Frame/Body 类型、Limits、错误类型与哨兵
  codec.go        边界读取器、DecodeFrame、AppendFrame、无状态 Codec
  stream.go       切片免疫的流式 Reader、并发安全 Writer、SafeBuffer
  assembler.go    序列号顺序校验 + C/F/A 重组 + Abort 处理
  session.go      Reader+Assembler 的事件驱动读循环
  negotiation.go  HEL/ACK 缓冲区协商与一致性校验
  builder.go      六类帧的规范构造器
  *_test.go       往返、矩阵、边界攻击、随机切片、并发 race、Fuzz、Example
```

## 验证

```bash
go build ./...
go vet ./...
go test -count=1 ./...
go test -race -count=1 ./...
go test -run='^$' -fuzz=FuzzDecodeFrame -fuzztime=20s ./opcua/frame
```

测试覆盖：六种帧全字段往返且重编码字节一致；全部合法/违法类型×分片矩阵；
MessageSize 0/1/7、类型最小尺寸、超协商上限、截断；长度前缀负值/越界/超长/尾部字节；
25+ 种子 × 5 种随机切片宽度与单字节读取；32 协程共享 Codec 与 24 协程共享 Writer；
序列号缺口/重复/回绕/中止乱序、RequestId/Channel/ChunkCount/MaxMessageSize 拒绝；
约 380 万次 Fuzz 执行无 panic。

## 规范依据

- OPC 10000-6 Part 6: Mappings — Message Header（Table 57/73）、Hello/Acknowledge/Error、
  MessageChunk structure、Message abort body（Table 63）、SequenceHeader、错误码
  `Bad_TcpMessageTooLarge`。
- 关键结论：`IsFinal` 仅对 `MSG` 有意义，其余类型恒为 `F`；ERR/Abort Reason 与
  EndpointUrl 上限 4096 字节；缓冲区常规下限 8192（ECC 可 1024）。
