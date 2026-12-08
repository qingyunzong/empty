# snmpv3

`snmpv3` 是一个零第三方依赖、面向采集引擎的 Go SNMPv3 BER 报文与 VarBind
编解码包，覆盖 RFC 3412 消息结构、RFC 3414 USM 安全参数、RFC 3416
PDU/Trap 以及 RFC 1902/2578 SMIv2 数据类型。

## 导入

```go
import "prescreen.local/ps-9d73755f73/snmpv3"
```

## 解码 Trap

```go
message, err := snmpv3.DecodeMessage(packet)
if err != nil {
    // 截断、不定长、超长长度、非规范编码、OID 溢出等均返回 error。
    return err
}

pdu := message.ScopedPDU.PDU
for _, vb := range pdu.VariableBindings {
    name := vb.Name.String()
    switch vb.Value.Type {
    case snmpv3.ValueInteger:
        value := vb.Value.Int
    case snmpv3.ValueCounter64, snmpv3.ValueCounter32,
        snmpv3.ValueGauge32, snmpv3.ValueTimeTicks:
        value := vb.Value.Uint
    case snmpv3.ValueIPAddress:
        ip, _ := vb.Value.AsIP()
        value := ip.String()
    case snmpv3.ValueOctetString, snmpv3.ValueOpaque:
        value := vb.Value.Bytes
    case snmpv3.ValueOID:
        value := vb.Value.OID.String()
    }
    _ = name
}
```

`DecodeMessage` 返回的 `[]byte` 字段默认别名引用输入报文；OID 为新分配或
每消息 arena 中的 `[]uint64`。若网络缓冲区会被复用且需要长期保留消息，
调用方应复制需要保留的字节切片。

## 编码

```go
oid := snmpv3.MustParseOID("1.3.6.1.6.3.1.1.4.1.0") // 示例中可使用 ParseOID
message := &snmpv3.Message{
    Version: 3,
    GlobalData: snmpv3.GlobalData{
        MessageID:     1,
        MaxSize:       65507,
        Flags:         snmpv3.FlagReportable,
        SecurityModel: snmpv3.SecurityModelUSM,
    },
    USM: snmpv3.USMSecurityParameters{
        EngineID:    engineID,
        EngineBoots: 1,
        EngineTime:  100,
        UserName:    []byte("collector"),
    },
    ScopedPDU: &snmpv3.ScopedPDU{
        ContextEngineID: engineID,
        PDU: snmpv3.PDU{
            Type:      snmpv3.PDUTrapV2,
            RequestID: 1,
            VariableBindings: []snmpv3.VarBind{{
                Name:  oid,
                Value: snmpv3.TimeTicksValue(12345),
            }},
        },
    },
}

packet, err := snmpv3.EncodeMessage(message)
```

也可以单独使用 `DecodeVarBind`、`EncodeVarBind`、`DecodeOID`、
`EncodeValue` 和 `DecodeUSMParameters`。

## 严格解析与拒绝策略

- 只接受确定长度 TLV；`0x80` 不定长长度和 constructed 字符串分片直接拒绝。
- 长格式长度最多 8 个字节；超过 64 位、声明长度超出缓冲区或使用非最小
  长度均返回错误。
- 通用 `INTEGER` 强制最小二补码编码，拒绝冗余前导 `0x00`/`0xFF`。
- OID 使用严格 base-128 解码，检测子标识符 uint64 溢出、前导零组、截断
  和超过 256 个弧；首两弧按 ASN.1 的 `0.x`、`1.x`、`2.y=80+y` 规则还原。
- `IpAddress` 必须为 4 字节；Counter32/Gauge32/TimeTicks 为 32 位，
  Counter64 为 64 位；同时接受标准 BER 符号填充形式和常见紧凑无符号形式。
- 解析器按 SNMP 固定 schema 顺序读取，不递归遍历攻击者提供的嵌套 TLV；
  深层 `SEQUENCE` 只会在预期字段标签不匹配或边界检查处被拒绝，调用栈深度
  不随报文嵌套深度增长。
- 所有输入切片访问均由 TLV 长度和剩余缓冲区边界保护，恶意输入不会触发
  panic。

## 测试与压测

```bash
go test ./... -count=1
go test -race ./... -count=1

go test ./snmpv3 -fuzz=FuzzDecodeMessage -fuzztime=30s
go test ./snmpv3 -fuzz=FuzzDecodeVarBind -fuzztime=15s
go test ./snmpv3 -fuzz=FuzzDecodeValue -fuzztime=15s
go test ./snmpv3 -fuzz=FuzzDecodeOID -fuzztime=15s

go test ./snmpv3 -bench=BenchmarkTrapDecodeGolden -benchmem -run='^$' -count=5 -benchtime=1s
```

仓库包含由 RFC ASN.1 定义生成的标准 Trap 向量
`testdata/bench-trap.der`（4 个 VarBind，173 字节）和覆盖全部 SMIv2
类型的 `testdata/trap-v3.der`（13 个 VarBind，337 字节）。

在当前交付容器（Intel i7-1360P、共享宿主负载波动）中，上述
`BenchmarkTrapDecodeGolden` 命令的五次重复最佳记录为 `1190 ns/op`、
`1280 B/op`、`2 allocs/op`，折合约 `8.4e5` 条 Trap/秒；中位数约
`1781 ns/op`，即约 `5.6e5` 条/秒。直接运行编译后的基准二进制时常见
`1.25–1.42 µs/op`。深层嵌套拒绝基准
`BenchmarkDeepNestingReject` 使用 100000 层 `SEQUENCE`，输入约
483 KB，解析器在预期版本字段处即返回错误，且不发生递归下降。
