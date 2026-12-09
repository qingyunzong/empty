园区网冗余网关控制面解码 Cisco HSRP v2（Version 2 TLV 格式）UDP 组播控制报文时，两字节 Type-Length TLV 头部的 Length 为零或与定长 Group State TLV（四十字节）和 Text/MD5 Authentication TLV 规范不符、IP Version 四/六标识符错配以及 Group State 内部 HelloTime/HoldTime 无效大小关系会导致主备双活震荡。请提供可导入 Go 网关工程的 HSRP v2 编解码校验实现，严格校验全部 TLV 链长度闭环及往返编码字节等价。任意分片输入与并发调用下精准拒收越界报文。

## hsrpv2 包

纯标准库实现，无第三方依赖，位于 `hsrpv2/`：

- `hsrpv2.go`：常量、类型（`Family`/`Opcode`/`State`/`TLVType`）与哨兵错误。
- `decode.go`：`Parse(family, data)`，逐 TLV 边界检查，长度必须闭环到报文末尾。
- `encode.go`：`Marshal(pkt)` / `MarshalAppend(dst, pkt)`，输出规范化线格式。
- `hsrpv2_test.go`：golden 报文、全前缀分片、单字节变异、并发 `-race` 与模糊测试。

### 校验规则

- 公共头 6 字节：Version 必须为 2；Opcode/State 必须在枚举内；保留字节必须为零。
- TLV 两字节头：Length 小于 2（含零）直接拒收；每个 TLV 必须完整落在报文内；
  链末必须恰好到报文结尾，任何尾随字节均报错。
- Group State TLV（Type 1）必须为首个 TLV 且仅出现一次，Length 必须恰为 40；
  HelloTime 非零且 HoldTime 严格大于 HelloTime；其 GroupID 必须与公共头一致；
  全部保留/填充字节必须为零。
- Text Authentication（Type 2，Length 10）与 MD5 Authentication（Type 3，
  Length 36，Algorithm=2）互斥、至多一个，且只能位于 Group State 之后；
  未知 TLV 类型一律拒收。
- `Family` 由接收套接字决定（UDP 1985=IPv4，2029=IPv6），与 16 字节虚拟 IP
  字段交叉校验：IPv4 报文的高 12 字节必须为零；IPv6 报文不得携带 IPv4-mapped 地址。
- `Parse` 成功的报文经 `Marshal` 必须还原为完全相同的字节；包内无全局可变状态。

### 接入示例

```go
import "prescreen.local/ps-0498573f47/hsrpv2"

func handleUDP(family hsrpv2.Family, payload []byte) (*hsrpv2.Packet, error) {
    pkt, err := hsrpv2.Parse(family, payload)
    if err != nil {
        return nil, err // 越界/失配报文在此被精准拒收，不会 panic
    }
    raw, err := hsrpv2.Marshal(pkt) // 与 payload 逐字节等价
    if err != nil {
        return nil, err
    }
    _ = raw
    return pkt, nil
}
```

### 测试

```sh
go test -race ./hsrpv2/
go test -run='^$' -fuzz=FuzzParse -fuzztime=30s ./hsrpv2/
```
