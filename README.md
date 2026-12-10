金融与通信高精度授时审计网关在解析封装后的 PTPv2（IEEE 1588-2008/2019）报文流时，现有解析器面对声明报文长度小于三十四字节公共头、特定消息体长度不足、尾部附加 TLV 长度非偶数或越界以及跨包半帧截断时，频发越界恐慌和时钟域时间戳错乱。

请为该授时审计网关在当前仓库实现一个可导入的 Go 编解码包组件（供网关服务直接嵌入调用），处理 PTPv2 流式编解码，满足以下验收目标：
1. 完整支持 Sync、Follow_Up、Delay_Req、Delay_Resp、Announce 及尾部 TLV 链的解码与往返编码，对非法版本与传输域、报文长度与类型最小尺寸冲突、TLV 越界与奇数字节畸形及截断输入稳定拒绝且无崩溃。
2. 同一字节流按整块、随机切分与逐字节输入所得报文序列和错误点完全一致，多时钟域并发解码通过竞态检查。
3. 单实例工作内存严格受限于可配置上限（默认不超过四兆字节），单核处理连续混合授时流时吞吐稳定达到每秒二十五万帧以上，并提供覆盖畸形对抗、分片等价、并发与性能的测试。

## PTPv2 流式编解码组件

`ptpv2/` 提供可直接导入的 Go 包：

```go
import "prescreen.local/ps-c827910a5b/ptpv2"

// 单帧解码（UDP 数据报或已按 messageLength 切出的完整帧）
message, err := ptpv2.DecodeMessage(frame)
if err != nil {
    var parseErr *ptpv2.ParseError
    if errors.As(err, &parseErr) {
        // parseErr.Kind 与 parseErr.Offset 可用于审计定位
    }
    return err
}

// 往返编码；MessageLength 由编码器按结构精确写入
encoded, err := ptpv2.EncodeMessage(message)
```

流式字节（TCP 风格拼接、跨 UDP/批次重组或网关内部字节流）使用 `StreamDecoder`：

```go
decoder, err := ptpv2.NewStreamDecoder(
    ptpv2.WithMaxMemory(4 << 20), // 默认值，单实例保留缓冲上限 4 MiB
    ptpv2.WithAllowedDomains(0, 1, 2),
)
if err != nil {
    return err
}

messages, err := decoder.Feed(chunk) // chunk 边界任意
// 处理 messages；err 为 *ptpv2.ParseError 时可记录 Kind/Offset

_, err = decoder.Finish() // 末尾残留半帧返回 KindTruncated
```

也可以直接包装 `io.Reader`：

```go
reader, _ := ptpv2.NewReader(conn)
for {
    message, err := reader.Next()
    if errors.Is(err, io.EOF) {
        break
    }
    if err != nil {
        return err
    }
    _ = message
}
```

关键实现约定：

- 支持 `Sync`、`Follow_Up`、`Delay_Req`、`Delay_Resp`、`Announce` 及多条尾部 TLV；保留 header 保留字节、correction raw int64、ClockIdentity 和 TLV value，保证解码后再编码字节一致。
- 默认接受 PTPv2.0（版本字节 `0x02`）与 PTPv2.1（`0x12`，minor=1）；可通过 `WithAllowedMinorVersions`、`WithAllowedDomains`、`WithAllowedTransportSpecific` 配置审计策略。
- 所有切片访问前检查长度；拒绝 header < 34、`messageLength < 34`、类型最小尺寸冲突、声明长度截断、TLV 头截断/越界和奇数 `lengthField`。
- `StreamDecoder` 不依赖分块大小；绝对偏移 `ParseError.Offset` 在整块、固定切分、随机切分和逐字节输入下一致。每个时钟域/会话使用独立实例；`DecodeMessage` 无状态，可并发调用。
- `WithMaxMemory` 限制 decoder 保留字节与内部缓冲容量；选项校验要求 `MaxMemory >= MaxFrameSize`，默认帧上限为 uint16 最大值 65535。

验证命令：

```bash
go test ./...
go test -race ./...
GOMAXPROCS=1 go test ./ptpv2 -run TestThroughputContract -count=1 -v
go test ./ptpv2 -run '^$' -bench=. -benchtime=1s
```

测试位于 `ptpv2/*_test.go`，覆盖五类消息往返、金标准字节映射、畸形矩阵、20k 随机变异/Fuzz、八种分片等价、24 个时钟域并发与 8 个无状态解码 worker 的竞态测试、内存上限和 200k 混合帧性能契约。
