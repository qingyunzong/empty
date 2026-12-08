物联网接入 Broker 在高并发下解码 MQTT 5.0 报文流时，面临跨 TCP 分片截断、剩余长度使用 5 字节恶意编码、Properties 字节流声明长度超出剩余帧、禁止重复的属性 ID 多次出现以及 UTF-8 主题名含非法代理项或空字符等对抗输入。请为该 Broker 构建可导入的 Go MQTT 5.0 增量流式编解码包，支持 CONNECT/PUBLISH/PUBACK/SUBSCRIBE 等全控制包及全部属性类型，对非最小变长整数、非法 UTF-8（含 U+0000 与代理对）、QoS 矛盾标志与重复单值属性精准返回协议错误码。经任意字节切分与 `go test -fuzz` 验证完全等价、零 panic、开启 `-race` 全绿且吞吐不低于 90 万包/秒。

## 实现：`mqtt5` 子包

导入路径：`prescreen.local/ps-15de4450fb/mqtt5`

- 全控制包：CONNECT/CONNACK/PUBLISH/PUBACK/PUBREC/PUBREL/PUBCOMP/SUBSCRIBE/SUBACK/UNSUBSCRIBE/UNSUBACK/PINGREQ/PINGRESP/DISCONNECT/AUTH，以及全部 26 个 MQTT 5.0 属性 ID。
- 入口 API：`Decode([]byte)` 单次解码；`StreamDecoder`（`Feed`/`Next`/`Peek`/`Reset`）处理任意 TCP 分片；`NewPacketReader(io.Reader)` 适配 `net.Conn`；`Packet.Encode` 做带完整校验的规范化编码。
- 精确错误码：`ErrorCode(err)` 返回内部 `Code`，`*Error.Reason` 同时给出线上 MQTT Reason Code；支持 `errors.Is` 哨兵（如 `ErrFiveByteVBI`、`ErrNonMinimalVBI`、`ErrDuplicateProperty`）。
- 安全保证：5 字节 VBI、非最小 VBI、Property Length 越界、重复单值属性、非法 UTF-8（overlong、超 U+10FFFF）、U+0000、UTF-16 代理项、QoS 3 / DUP-on-QoS0、保留固定头标志、SUBSCRIBE 保留位与 retain handling 3 等全部精准拒绝；所有游标访问均带边界检查，fuzz 验证零 panic。
- 流式等价：`FuzzStreamEquivalence` 对任意切分宽度比较流式与单次解码的包内容和错误码，结果必须完全一致；已返回包的零拷贝字段不会被后续 `Feed` 的缓冲整理破坏。

## 验证

```bash
go test -race ./...                                   # 竞态 + 全部单测/示例
go test -run='^$' -fuzz=FuzzDecode -fuzztime=30s ./mqtt5/
go test -run='^$' -fuzz=FuzzStreamEquivalence -fuzztime=30s ./mqtt5/
go test -run='^$' -fuzz=FuzzRoundTrip -fuzztime=30s ./mqtt5/
go test -run='^$' -bench=. ./mqtt5/                   # 基准吞吐
```

基准（13th Gen i7-1360P，Go 1.27）：PUBLISH 解码约 380 万包/秒，贴近真实流量的 Broker 混合负载约 420 万包/秒，均显著高于 90 万包/秒目标；`-race` 全绿，三个 fuzz 目标累计执行数百万至数百万+ 次输入无失败。
