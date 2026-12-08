# OSPFv3 拓扑采集安全编解码包

核心网自治系统拓扑采集器的 OSPFv3（RFC 5340）报文与 LSA 严格校验包，模块路径为
`prescreen.local/ps-ac9afe7f7a`，包名为 `ospfv3`。包只依赖标准库，可直接导入。

## 覆盖范围

- 五类分组：Hello、Database Description、Link State Request、Link State Update、
  Link State Acknowledgment。
- LSA 类型：Router、Network、Inter-Area Router、Inter-Area Prefix、AS-External、
  NSSA-External、Link-Local、Intra-Area Prefix。
- Group Membership 与未分配/未来 LSA 功能码不猜测语义，按 `UnknownLSA` 原样复制
  透传，仍执行长度、年龄与 Fletcher-16 校验。
- LSA 类型按 RFC 5340 的 16 位编码处理：U 位、S2/S1 泛洪作用域、13 位功能码。

## 严格校验

- 报文 `Packet Length` 必须与输入缓冲长度完全一致；截断、超长或附带认证式尾字节
  均被拒绝。
- 报文头版本必须为 3，类型必须为 1..5，保留字节必须为 0，Internet 校验和必须正确。
- LSA `Length` 必须不小于 20 且与输入完全一致；LSU 中 LSA 数量、逐条长度和剩余字节
  必须精确闭合。
- LS Age 低 15 位不得超过 3600 秒，DoNotAge 位单独解码。
- LSA Fletcher-16 校验覆盖除 LS Age 外的完整 LSA，校验字段按零参与生成。
- IPv6 前缀 PrefixLength 不得超过 128；地址字节数按 `ceil(PrefixLength/8)` 计算，
  并严格补齐到 32 位边界。保留位、填充字节和前缀长度之外地址位必须为零。
- Router-LSA 链接数、Network-LSA 邻居数、Intra-Area Prefix-LSA 前缀数与实际长度
  必须一致；保留字段必须为零。

## 快速使用

```go
raw := receive() // 完整 OSPFv3 报文
p, err := ospfv3.DecodePacket(raw)
if err != nil {
    // 长度、校验和、LSA 或前缀边界异常，直接丢弃
    return
}
switch p.Header.Type {
case ospfv3.PacketLinkStateUpdate:
    for _, lsa := range p.LSU.LSAs {
        if lsa.Unknown != nil {
            passThrough(lsa.Header.Type, lsa.Unknown.Payload)
        }
    }
}

// 高频、零分配校验路径
if err := ospfv3.ValidatePacket(raw); err != nil {
    return
}
```

可复用缓冲：

```go
dec := ospfv3.NewDecoder()
enc := ospfv3.NewEncoder()

l, err := dec.LSA(lsaBytes)
out, err := enc.LSA(l)
```

`Decoder`/`Encoder` 非并发安全，每 goroutine 独立实例。未知 LSA 的 payload 会复制，
已知 LSA 的 body 切片引用输入缓冲，输入缓冲在 LSA 使用期间不得复用。

## 验证

```sh
go test ./...
go test -race ./...
go test -run=^$ -fuzz=FuzzDecodeLSA -fuzztime=8s
go test -run=^$ -fuzz=FuzzDecodePacket -fuzztime=8s
go test -run=^$ -fuzz=FuzzChecksumBoundaries -fuzztime=8s
go test -run=^$ -bench=. -benchtime=1s -cpu=1
```

本机（Intel i7-1360P，单核）实测：

| 路径 | 吞吐 | 分配 |
| --- | ---: | ---: |
| `DecodeLSAHeader` | ~85,000,000 次/秒 | 0 |
| `ValidateLSA` | ~22,000,000 次/秒 | 0 |
| `DecodeLSA` | ~3,850,000 次/秒 | 3 allocs/op |
| `MarshalLSA` | ~9,150,000 次/秒 | 1 alloc/op |
| `DecodeLSUPacket` 按每条 LSA 折算 | ~1,800,000 条/秒 | 25 allocs/9 LSA |

`ValidateLSA` 单核吞吐远超 600,000 条/秒目标；fuzz 与 `-race` 均无崩溃、无数据竞争。
