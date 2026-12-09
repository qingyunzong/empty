裸金属管控平面的带外接入服务解码 IPMI v2.0 / RMCP+ 二进制报文时，RMCP 0x06 版本头与消息类别冲突、Session 2.0 载荷加密/认证标志位与变长头及尾部 Integrity Pad Length 自相矛盾、Pad 字节超出整体长度常触发越界 panic。请交付可导入 Go 管控服务的 RMCP+/IPMI 流式编解码校验包，确保严格校验全部位域与填充闭合，在多核并发竞态测试下零异常。

## 交付物

`rmcp/` 是纯标准库、无第三方依赖、可直接导入的 Go 包：

```go
import "prescreen.local/ps-0ba8249898/rmcp"
```

覆盖 RMCP/ASF/IPMI v2.0 RMCP+ 线格式（IPMI 2.0 Rev1.1 第 13 章、ASF 2.0）：

- RMCP 头：版本必须 `0x06`、保留字节必须 `0x00`；Message Class 字节按 `ACK(0x80) | 保留位(0x60) | 类别(0x1F)` 严格拆解，`6=ASF`、`7=IPMI/RMCP+`、`8=OEM`。版本号 `0x06` 与 ASF 类别值撞车时按类别分流，ASF Ping/Pong 不会被误判为 Session 2.0。
- RMCP+ 会话头 16 字节定长：AuthType/Format 高保留 nibble、Payload Type 的 `0x80` 加密位与 `0x40` 认证位、低 6 位载荷类型（`0x00` IPMI、`0x01` SOL、`0x10/0x11` Open Session、`0x12–0x15` RAKP、`0x16/0x17` Close）、Session ID、Session Sequence、16 位 Payload Length 全部做边界与闭合校验。
- 安全尾部：`Data | Integrity Pad(0xFF) | Integrity Pad Length | Next Header(0x07) | Integrity Data` 按协商的标签长度（12/16/20/32，默认自动探测标准长度）定位；强制校验 Pad Length 不越界、4 字节对齐闭合、Pad 填充、Next Header；加密区按 AES-CBC-128 块对齐校验，并提供解密后的 Confidentiality Pad Length（≤15）校验/去填充辅助。
- 所有切片访问均先做边界检查，畸形输入一律返回 `*rmcp.ValidationError`（可用 `rmcp.CodeOf(err)` 分类），绝不 panic。
- `Parse`/`ParseDatagram`/`Validate` 为无状态函数，可多核并发调用；`StreamDecoder`/`StreamEncoder` 面向 `io.Reader/Writer` 流式分帧（原生 UDP 请对每个数据报调用 `ParseDatagram`）。
- `Builder` 负责出站构包：自动计算闭合 Integrity Pad、先回填最终 Payload Length 再调用 `Signer`（签名覆盖 `offset 4 .. Next Header`，与规范完整性覆盖范围一致），加密体可用 `AppendConfidentialityPadding` 填充后再交给 AES。

## 快速使用

```go
// UDP 623 收到一个数据报
pkt, err := rmcp.ParseDatagram(udpPayload,
    rmcp.WithIntegrityTagLength(12),      // 协商的完整性算法标签长度
    rmcp.WithConfidentialityBlockSize(16)) // AES-CBC-128
if err != nil {
    return rmcp.CodeOf(err) // truncated / pad_overflow / length_mismatch ...
}
if pkt.IsRMCPPlus() && pkt.Security != nil {
    covered := pkt.IntegrityCovered() // AuthType 字节 .. Next Header
    mac := hmac.New(sha256.New, sessionIntegrityKey)
    mac.Write(covered)
    if !hmac.Equal(mac.Sum(nil)[:12], pkt.Security.IntegrityData) {
        // 丢弃
    }
}

raw, err := (&rmcp.Builder{
    Sequence: 0xFF, PayloadType: rmcp.PayloadIPMI,
    Encrypted: true, Authenticated: true,
    SessionID: sid, SequenceNumber: seq, Body: ciphertext,
    Signer: signHMAC,
}).Build(rmcp.WithIntegrityTagLength(12), rmcp.WithConfidentialityBlockSize(16))
```

## 验证

```bash
go build ./...
go vet ./...
gofmt -l .
GOMAXPROCS=8 go test -race -count=1 ./...
go test -run='^$' -fuzz=FuzzParse -fuzztime=30s ./rmcp/
```

测试包含：Golden ASF Ping/Pong、手工构造 RMCP+ Open Session、认证+加密闭合往返、12/16 字节标签自动探测、D=0..40 填充闭合表、Pad Length 越界/截断/坏 Next Header/坏 Pad 字节/对齐失败、版本-类别冲突、长度矛盾、截断输入、流式分帧、机密性填充，以及 16 goroutine × 120 轮并发锤打与 fuzz（数百万次随机/变异输入零 panic）。
