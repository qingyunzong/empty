园区网冗余网关控制面解码 Cisco HSRP v2（Version 2 TLV 格式）UDP 组播控制报文时，两字节 Type-Length TLV 头部的 Length 为零或与定长 Group State TLV（四十字节）和 Text/MD5 Authentication TLV 规范不符、IP Version 四/六标识符错配以及 Group State 内部 HelloTime/HoldTime 无效大小关系会导致主备双活震荡。请提供可导入 Go 网关工程的 HSRP v2 编解码校验实现，严格校验全部 TLV 链长度闭环及往返编码字节等价。任意分片输入与并发调用下精准拒收越界报文。

## hsrpv2 包

`hsrpv2` 是无状态、纯函数的 HSRP v2 编解码包，仅依赖 Go 标准库，可直接 `import "prescreen.local/ps-0498573f47/hsrpv2"`。

### 线格式（大端）

- 公共头固定 16 字节：`version(4bit)=2` + `opcode(4bit)`、state、group(0..4095)、TTL、IP version(4/6)、2 字节保留位（必须为零）、8 字节 sender id。
- TLV 链中每个 TLV 为两字节 `Type, Length` 头，`Length` 仅计 value 字节，不含头部。
  - Type 1 Group State，`Length` 必须为 40：active IP `[16]`、standby IP `[16]`、HelloTime `uint32`、HoldTime `uint32`（毫秒）。IPv4 地址以 IPv4-mapped 形式存入 16 字节槽位。
  - Type 2 Text Authentication，`Length` 必须为 8。
  - Type 3 MD5 Authentication，`Length` 必须为 26：flags `uint16`、sequence `uint32`、digest `[16]`、保留 `[4]`（必须为零）。

### 拒收规则（均为可 `errors.Is` 比较的哨兵错误）

- 短于 16 字节头、版本位非 2、opcode/state 未定义、group > 4095、IP version 非 4/6、保留位非零。
- TLV `Length=0`、链在 TLV 边界处截断或尾部有残余字节、未知 TLV 类型、同类 TLV 重复、缺失 Group State。
- Group State 长度非 40、Text 长度非 8、MD5 长度非 26、MD5 保留位非零、Text 与 MD5 同时出现。
- HelloTime/HoldTime 为零，或 HoldTime 不严格大于 HelloTime。
- IP version 与 Group State 地址族错配（v4 标识下出现非 v4-mapped 地址，或 v6 标识下出现 v4-mapped 地址）。

### 保证

- 闭环：TLV 链必须恰好在最后一个 TLV 末尾结束，多一字节少一字节均拒收。
- 往返等价：任一被接受的报文满足 `Marshal(Unmarshal(b)) == b`，fuzz 测试对随机输入强制该性质。
- 分片安全：所有切片访问均先做边界检查，任意长度前缀只返回错误、绝不 panic。
- 并发安全：无包级可变状态、不保留入参切片；`go test -race` 与 32 goroutine × 200 次并发往返测试通过。

### 用法

```go
msg := &hsrpv2.Message{
    Header: hsrpv2.Header{
        Opcode: hsrpv2.OpHello, State: hsrpv2.StateActive,
        GroupID: 12, TTL: 1, IPVersion: hsrpv2.IPv4,
    },
    GroupState: hsrpv2.GroupStateTLV{HelloTime: 3000, HoldTime: 10000},
}
active, _ := netip.ParseAddr("192.0.2.1")
standby, _ := netip.ParseAddr("192.0.2.2")
msg.GroupState.SetActiveAddr(active)
msg.GroupState.SetStandbyAddr(standby)

wire, err := hsrpv2.Marshal(msg)        // 编码并完整语义校验
decoded, err := hsrpv2.Unmarshal(wire)  // 严格解码，越界即哨兵错误
```

### 测试

- `go test ./...`：拒收表（26 个畸形场景）、往返字节等价、全长度前缀分片、并发 `-race`、编码侧校验。
- `go test -fuzz=FuzzUnmarshal -fuzztime=30s ./hsrpv2/`：随机输入下不 panic，且接受的输入必须可字节等价重编码。
