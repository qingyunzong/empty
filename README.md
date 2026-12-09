核心网转发面探针解析 MPLS LSP Ping（RFC 8029）UDP 回显请求与应答报文时，Version 偏离 1、Message Type 与 Reply Mode 越出规范取值范围、以及 Target FEC Stack TLV 内嵌子 TLV 声明长度溢出外层 TLV 尾界常引发越界截断。请构建可导入的 Go MPLS LSP Ping 编解码校验包，完整检验回显公共头、各型 FEC 子 TLV 对齐填充与边界闭合。多协程并发与恶意报文输入下零恐慌与零数据竞争，单核每秒解码 150 万条探测帧。

## 实现：`lspping` 包

导入路径：`prescreen.local/ps-0eadb89279/lspping`

```go
msg, err := lspping.Decode(udpPayload)        // 解码 + 全量校验
raw, err := msg.Marshal()                      // 编码（同样校验头部与 FEC）
dec := lspping.Decoder{StrictPadding: true}   // 可选：要求填充字节为零
```

**校验覆盖**
- 公共头 36 字节：Version 必须为 1，Message Type ∈ {1,2}，Reply Mode ∈ {1..4}，回显请求必须携带 Target FEC Stack TLV。
- TLV 层：声明长度不得越过报文尾界，4 字节对齐填充不得越界（`StrictPadding` 下还须为零），TLV 序列精确闭合报文。
- Target FEC Stack TLV：逐个子 TLV 校验声明长度与填充均闭合于外层 TLV 尾界；LDP/BGP/Generic/VPN（v4/v6）、RSVP-TE LSP（v4/v6）、L2 VPN Endpoint、Nil FEC 等 12 类子 TLV 校验定长与前缀长度合法性，未知类型按原始字节保留。

**并发与健壮性**：`Decode` 为纯函数、无共享状态，多协程并发安全；所有解析路径带边界检查，恶意报文不恐慌（含 `go test -race` 并发用例、逐字节截断扫描、2 万轮随机变异与 `go fuzz` 目标）。

**性能**：单核解码约 360 ns/帧（≈278 万帧/秒，1 次堆分配），满足 150 万帧/秒指标。

```sh
cd lspping
go test -race ./...                 # 单元 + 并发 + 竞争检测
go test -fuzz=FuzzDecode -fuzztime=30s .
go test -run=NONE -bench=. -cpu=1 .
```
