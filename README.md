企业骨干网路由审计采集服务在解析封装后的 EIGRP（RFC 7868）协议流时，现有组件面对非法版本号与操作码、校验和失配、路由条目长度小于四字节或越出报文边界、变长目的前缀位长超限以及半包截断时，频繁触发越界切片恐慌和路由视图污染。

请为该路由审计采集服务在当前仓库实现一个可导入的 Go 编解码包组件（供服务直接嵌入调用），处理 EIGRP 协议流式编解码，满足以下验收目标：
1. 准确支持通用二十字节头、参数、软件版本、IPv4/IPv6 内部与外部路由项的解码与往返编码，对非法版本与操作码、校验和错误、条目长度越界、前缀位长超规及截断载荷稳定拒绝且无崩溃。
2. 连续字节流按整包、随机分片与逐字节输入所得报文序列和拒绝位置完全等价，多自治域并发解码通过竞态检测。
3. 单实例工作内存严格受限于可配置上界（默认不超过四兆字节），单核处理连续混合路由流时吞吐稳定达到每秒二十五万帧以上，并提供涵盖边界校验、分片等价、并发与性能基准的测试。

## eigrp 包

实现位于 `eigrp/`，导入路径 `prescreen.local/ps-b19f01aaca/eigrp`，
可被采集服务直接嵌入，无第三方依赖。

### 能力

- 通用 20 字节头、General Parameters、Software Version、Next Multicast
  Sequence，以及 IPv4/IPv6 内部/外部路由 TLV 的解码与字节级往返编码；
  未识别 TLV 以 `RawTLV` 原样保留。
- 所有长度/边界均为显式校验，对非法版本、非法操作码、校验和失配、
  TLV 长度小于 4 或越界、前缀位长超过 32/128、半包截断一律返回
  哨兵错误（`ErrInvalidVersion`、`ErrChecksum`、`ErrTLVOverflow` 等），
  不发生越界切片，也不会把半截报文送入路由视图。
- `Decoder` 支持任意分片（整包、随机分片、逐字节）的流式重组，
  拒绝位置以绝对流偏移 `RejectError.Offset` 给出，三种喂入方式结果完全一致。
- 单实例工作内存由 `NewDecoderWithMemory` 严格约束，默认
  `DefaultMaxMemory = 4 MiB`；超限返回 `ErrMemoryLimit` 且进入粘滞失败，
  `Reset` 后才可复用。

### 快速使用

```go
import "prescreen.local/ps-b19f01aaca/eigrp"

dec := eigrp.NewDecoder() // 或 NewDecoderWithMemory(1 << 20)
for chunk := range networkChunks {
    if _, err := dec.Write(chunk); err != nil { /* 内存或粘滞错误 */ }
    for {
        pkt, err := dec.Next()
        if errors.Is(err, eigrp.ErrNeedMore) || err == io.EOF { break }
        if err != nil { var r *eigrp.RejectError; errors.As(err, &r); break }
        ingest(pkt) // 仅完整校验通过的报文进入视图
    }
}
```

单包场景直接使用 `eigrp.Unmarshal(frame)` 与 `(*Packet).Marshal()`，
编码时校验和自动重算。

### 测试与基准

- `go test ./...`：边界拒绝、往返编码、分片等价、半包截断、内存上界、
  多自治域并发及吞吐门禁（`TestThroughput`，要求 ≥ 250k 帧/秒）。
- `go test -race ./...`：竞态检测。
- `go test -fuzz=FuzzUnmarshal -fuzztime=30s ./eigrp` 与 `FuzzDecoder`：
  对抗输入无恐慌、不超内存。
- `go test -bench=. ./eigrp`：解码、流式重组与校验和基准。
