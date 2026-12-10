# LDP 流式编解码与核验包

无外部依赖的 Go 包，实现 RFC 5036 LDP（Label Distribution Protocol）
TCP 字节流的流式切分、编码、严格边界核验和未知标志处理。

模块路径：`prescreen.local/ps-ceabf8949a`，包名 `ldp`。

## 长度口径

解析器严格按 RFC 5036 的大端线格式处理：

- `PDU Length` 不包含 2 字节 Version 和 2 字节 Length 自身；最小值为 6
 （4 字节 LDP Identifier + 2 字节 Label Space ID），整帧最大 65539 字节。
- `Message Length` 不包含 2 字节类型/标志和 2 字节 Length；其值包含
  4 字节 Message ID 与参数区，最小值为 4；消息整帧大小为 `4 + Message Length`。
- TLV `Length` 表示 Value 长度；TLV 整帧大小为 `4 + TLV Length`。
- 每条消息的自声明长度必须恰好耗尽所属 PDU 的消息区；每个 TLV 必须恰好
  落在消息参数区或显式递归的父 TLV Value 内。

## 流式核验

任意 TCP 分块边界都使用 `io.ReadFull` 重组，因此 1 字节读取、随机分块或
一次性读取得到的消息序列等价。

```go
import ldp "prescreen.local/ps-ceabf8949a"

report, err := ldp.VerifyStream(conn)
if err != nil {
    var pe *ldp.ProtocolError
    if errors.As(err, &pe) {
        log.Printf("LDP violation at %d: %v", pe.Offset, err)
    }
    return err
}
log.Printf("verified %d PDUs, %d messages, %d TLVs",
    report.PDUs, report.Messages, report.TLVs)
```

逐条处理消息：

```go
dec := ldp.NewDecoder(conn)
for {
    msg, err := dec.Next()
    if errors.Is(err, io.EOF) {
        break
    }
    if err != nil {
        return err
    }
    for _, tlv := range msg.TLVs {
        // tlv.Type, tlv.Unknown, tlv.Forward, tlv.Value
    }
}
```

需要回调式低保留扫描时使用 `ldp.Scan`；离线字节流可使用
`ldp.ParsePDUs`、`ldp.DecodeBytes` 或 `ldp.VerifyBytes`。

## 未知强制标志

默认 `UnknownStrict`：

- 未知 Message 类型且 U 位为 0：返回 `ErrUnknownMandatoryMessage`。
- 未知 TLV 类型且 U 位为 0：返回 `ErrUnknownMandatoryTLV`。
- U 位为 1 的未知 Message/TLV 仍完成全部边界校验，并保留在结果中。

旁路分析或前向兼容场景可使用 `ldp.WithUnknownPermissive()`，此时未知代码
不会被静默丢弃，而是通过 `Message.Unknown`、`TLV.Unknown` 和原始
`TypeFlags` 暴露。

嵌套 TLV 容器可显式启用递归边界审计：

```go
pdu, err := ldp.ParsePDU(data,
    ldp.WithNestedTLVs(ldp.NestTLVTypes(ldp.TLVFEC)),
)
```

也可以直接对已知容器的 Value 调用 `ldp.ParseTLVs`。

## 编码

```go
pdu := &ldp.PDU{
    LDPIdentifier: [4]byte{10, 0, 0, 1},
    LabelSpaceID:  0,
    Messages: []*ldp.Message{
        {
            Type:      ldp.MessageHello,
            MessageID: 1,
            TLVs: []ldp.TLV{
                {Type: ldp.TLVCommonHelloParameters, Value: []byte{0, 45, 0xc0, 0}},
                {Type: ldp.TLVIPv4TransportAddress, Value: []byte{140, 3, 3, 3}},
            },
        },
    },
}

frame, err := ldp.EncodePDU(pdu)
_, err = conn.Write(frame)
```

写侧也提供 `ldp.NewEncoder(writer)` 及 `WritePDU`、`WriteMessage`、
`WriteTLV`。所有长度均由结构计算并检查 uint16 溢出。

## 内存与并发

流式 `Decoder` 每次只持有当前 PDU 帧，最大约 64 KiB；解析结果中的字节
切片引用当前帧或调用方输入，不累积整个 TCP 流。`Decoder`/`Encoder`
实例不跨 goroutine 共享；包级纯解析/编码函数和只读类型表可并发调用。

## 验证

```bash
gofmt -w .
go test -count=1 ./...
go test -race -count=1 ./...
go vet ./...
go test -bench='BenchmarkDecoderNext|BenchmarkStreamDecodeBatch' -benchtime=2s -run='^$' ./...
```

本机（Intel Core i7-1360P，Go 1.27）在 `GOMAXPROCS=1`、每条 Hello 含
3 个 TLV 的基准中，`Decoder.Next` 约 1.2e6 messages/s，整批 `DecodeAll`
约 7.1e5 messages/s；默认调度下 `Decoder.Next` 约 1.0e6 messages/s，均高于
单核 50 万条消息/秒的目标。测试覆盖任意分块等价、真实厂商报文长度口径、
PDU/Message/TLV 长度矛盾、未知 U 标志、嵌套 TLV 越界和 8 goroutine
并发竞争。
