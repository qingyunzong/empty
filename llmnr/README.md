# llmnr — 加固版 LLMNR 编解码校验包

纯标准库实现的 LLMNR（RFC 4795）编解码器，面向防护引擎场景，强调对
恶意输入的零恐慌与可复用的零分配解码热路径。

## 安全校验覆盖

- **12 字节定界头**：短于 12 字节直接返回 `ErrShortPacket`，全程下标越界检查。
- **标志位约束**（`validateFlags`）：
  - T（tentative，bit5）必须为 0，置位返回 `ErrIllegalTentative`；
  - 4 位 OPCODE 与 Z 保留位（bit4）必须为 0，置位返回 `ErrReservedSet`；
  - 查询报文中 RCODE 必须为 0（`ErrQueryRCode`），C/TC 必须为 0
    （`ErrQueryFlag`）；响应报文中 C、TC、RCODE 允许使用。
- **矛盾计数**（`validateCounts`）：查询/响应均最多 1 个 Question；
  Authority 区必须为空；查询不得携带 Answer，否则返回
  `ErrContradictoryCount`。所有限制可通过 `Config` 逐项放宽。
- **标签长度链**：仅接受标准标签（1..63）与压缩指针（11 前缀）；
  0x40 扩展标签等保留类型返回 `ErrReservedLabelType`；单标签超 63 字节
  返回 `ErrLabelTooLong`；名称线格式总长超 255 字节返回 `ErrNameTooLong`。
- **压缩指针**：偏移必须落在分组内、位于 12 字节头之后且严格向后指向；
  跨末尾返回 `ErrPointerOutOfBounds`，前向/自指环返回
  `ErrPointerForward`，并以 255 跳上限兜底 `ErrPointerCycle`，从结构上
  保证标签链无环、解码不失步。
- **资源区边界**：每条 RR 固定 10 字节尾与 RDATA 长度均做边界检查，
  RDATA 跨分组末尾返回 `ErrRDataOutOfBounds`；计数声明与实际数据不符、
  尾部多余字节分别返回 `ErrTruncated` / `ErrTrailingBytes`。
- **TCP 分片**：`Framer` 处理两字节大端长度前缀，逐字节喂入恶意分片也
  只会得到 `ErrIncompleteFrame`，并在取帧后压缩缓冲防止内存膨胀。

## 用法

```go
import "prescreen.local/ps-2fa3b1eda6/llmnr"

// 一次性解码（内部分配 Message）
msg, err := llmnr.Decode(packet)

// 热路径：复用 Message，零分配
decoder := llmnr.NewDecoder()
msg := &llmnr.Message{}
for _, packet := range packets {
    if err := decoder.DecodeInto(msg, packet); err != nil {
        continue // 恶意报文：记录并丢弃，绝不会 panic
    }
    _ = msg.Questions
}

// 编码（多播不压缩）/ 单播响应可压缩
wire, err := llmnr.Marshal(msg)
wire, err = llmnr.MarshalCompressed(msg)

// TCP 流式重组，每连接一个 Framer
framer := llmnr.NewFramer()
framer.Feed(chunk)
frame, err := framer.Next()
```

## 并发与性能

- `Decoder` 不可变、无状态，可被任意 goroutine 共享；每个 goroutine 持有
  自己的 `Message`/`Framer` 即可，`go test -race` 验证零数据竞争。
- `DecodeInto` 复用全部后备数组，`testing.AllocsPerRun` 为 0。
- 参考机（i7-1360P）基准约 52-57 ns/op，即单核约 **1800 万帧/秒**，
  高于 160 万帧/秒目标；响应帧（含 RR）约 70-82 ns/op。
- `go test -fuzz=FuzzDecodeNoPanic` 数百万随机字节序列无 panic，且成功
  解码的报文均可再次编码并往返解码。

## 文件结构

- `llmnr.go`：常量、标志位与错误哨兵；
- `types.go`：`Header`/`Flags`/`Name`/`Question`/`ResourceRecord`/`Message`；
- `decoder.go`：解码主流程、标志与计数约束、容量防护；
- `name.go`：标签链与压缩指针解析、名称构造；
- `encoder.go`：`Marshal`/`MarshalCompressed` 与结构校验；
- `tcp.go`：TCP 长度前缀分片重组；
- `*_test.go`：单元测试、fuzz、基准与可运行示例。
