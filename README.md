# SBE Safe Streaming Codec

`prescreen.local/ps-877bc5ccb7/sbe` 是零外部依赖的 Go（仅标准库）FIX SBE 风格二进制流编解码与严格核验包，面向低延迟撮合审计旁路解析。它同时提供：

- 标准 8 字节小端 SBE 消息头与 Schema 模板注册；
- 根块、嵌套 Repeating Group 维度头、多层组和尾部变长数据的递归边界核验；
- 任意字节流的无歧义切分 `Schema.Split` 与 `io.Reader` 流式核验 `StreamDecoder`；
- Schema 驱动的通用 `Node` 编解码；
- 与契约严格一致的高性能行情模板 `MarketSnapshot` 零分配解码路径；
- 攻击矩阵、全前缀截断、随机切块等价和 `-race` 高并发测试。

## 导入

```go
import "prescreen.local/ps-877bc5ccb7/sbe"
```

模块的 `go.mod` 仅声明 Go 版本，没有任何第三方 require。

## 线格式契约

包内采用与 FIX SBE 一致的紧凑小端布局：

```text
SBE Message Header (8 bytes)
  uint16 blockLength   // 根固定块长度，包含根标量字段和顶层组维度头
  uint16 templateId
  uint16 schemaId
  uint16 version
Root fixed block (blockLength bytes)
  fixed fields
  for each root group: dimension header = uint16 entryBlockLength + uint8/16/32 count
Root group sections
  for each group entry:
    entry fixed block (contract BlockLength bytes)
      fixed fields
      child group dimension headers
    child group sections (recursive)
    entry variable-length data: uint8/16/32 length + bytes
Root variable-length data
```

`Schema.Compile` 自动分配紧凑偏移、检查字段/维度重叠，并把根块和每个组条目块长度约束在 `uint16` 范围内。线上 `blockLength` 必须等于编译契约；这会直接拒绝根块长度错位和组块长度冲突。

## 高性能行情路径

```go
package main

import (
	"fmt"

	"prescreen.local/ps-877bc5ccb7/sbe"
)

func main() {
	market := &sbe.MarketSnapshot{
		Sequence: 1, SymbolID: 42, Symbol: []byte("AAPL"), BookCount: 1,
	}
	market.Books[0] = sbe.MarketBook{
		ID: 1, Name: []byte("BID"), LevelCount: 1,
		Levels: [sbe.MarketMaxLevels]sbe.QuoteLevel{
			{Price: 10000, Size: 100},
		},
	}

	frame, err := sbe.AppendMarket(nil, market)
	if err != nil {
		panic(err)
	}

	snapshot, err := sbe.DecodeMarket(frame)
	if err != nil {
		panic(err)
	}
	fmt.Println(snapshot.Sequence, string(snapshot.Symbol), snapshot.Books[0].Levels[0].Price)
}
```

`DecodeMarketInto` 可复用调用方结构体；基准中该路径为 `0 B/op`、`0 allocs/op`。`Symbol` 和 `Book.Name` 是输入缓冲区的零拷贝切片，使用时需保持原缓冲区存活。

## 通用 Schema 与流切分

```go
schema := sbe.NewSchema(1, 1)
template := sbe.NewTemplate(
	10, "Quote",
	[]sbe.Field{sbe.FieldDef("Seq", 1, sbe.U64())},
	[]*sbe.Group{sbe.NewGroup("Levels", 20, sbe.Width16,
		[]sbe.Field{
			sbe.FieldDef("Price", 21, sbe.I64()),
			sbe.FieldDef("Size", 22, sbe.U64()),
		}, nil, nil)},
	[]sbe.VarData{sbe.VarDataDef("Symbol", 30, sbe.Width32)},
)
if err := schema.Add(template); err != nil {
	panic(err)
}

node := sbe.NewNode()
node.Values["Seq"] = sbe.NodeU(1)
node.Groups["Levels"] = []*sbe.Node{{
	Values: map[string]sbe.NodeValue{
		"Price": sbe.NodeI(10000),
		"Size":  sbe.NodeU(100),
	},
}}
node.Data["Symbol"] = []byte("AAPL")

frame, err := sbe.AppendNode(nil, schema, 10, node)
if err != nil {
	panic(err)
}

span, err := sbe.VerifyFrame(frame, schema)
if err != nil {
	// 截断、块长度冲突、维度溢出或变长越界都会返回 *sbe.Violation。
	panic(err)
}
_ = span.End

var streamBytes []byte
frames, err := schema.Split(streamBytes)
if err != nil {
	panic(err)
}
for _, frame := range frames {
	node, err := sbe.DecodeNode(frame.Bytes, schema)
	_ = node
	_ = err
}
```

对 `io.Reader` 可使用不缓存整帧的核验器：

```go
decoder := sbe.NewStreamDecoder(reader, schema)
for {
	info, err := decoder.VerifyNext()
	if errors.Is(err, io.EOF) {
		break
	}
	if err != nil {
		auditReject(err)
		break
	}
	_ = info.FrameBytes
}
```

需要顺序写出帧时使用 `sbe.NewStreamWriter(writer)`，其 `WriteMarket` 和 `WriteNode` 复用输出缓冲。

## 攻击拦截

测试 `sbe/security_test.go` 覆盖并验证以下输入均被拒绝：

- 根消息头不足 8 字节、根块截断、根 `blockLength` 小于或大于模板契约；
- `schemaId`、`templateId`、`version` 不匹配或模板未知；
- 顶层和多层嵌套组的 `blockLength` 伪造为 `0`、`+1` 或其他冲突值；
- `uint8/16/32` 维度计数伪造为 `MaxUint*`，并通过 `count * blockLength` 与剩余字节的 checked arithmetic 拦截；
- 深层 `Width32` 嵌套组中的超大计数；
- 组内 `uint16` 变长名称和根 `uint32` 变长符号长度超出帧边界；
- 帧后尾随字节；
- 有效帧的每一个前缀；
- 1 字节到 64 字节切块以及 200 组随机切块下的流式等价性。

所有线上长度均按无符号整数处理；包内不把不可信 `blockLength` 或 count 转成有符号偏移。递归深度受 `Schema.MaxDepth`（默认 64）限制。

## 内存与性能

核验热路径不分配帧树；`Schema.Split` 的帧切片直接别名输入。`StreamDecoder` 复用最大 `uint16` 固定块缓冲（≤ 64 KiB）和 32 KiB 变长排空缓冲，不缓存完整消息。`DecodeMarketInto` 基准为零分配。

在本机（Intel i7-1360P、Go 1.27.1、`GOMAXPROCS=1`）实测：

```text
BenchmarkDecodeMarket        3328728       332.0 ns/op   0 B/op   0 allocs/op
BenchmarkVerifyMarketSchema   9853579       123.8 ns/op   0 B/op   0 allocs/op
BenchmarkEncodeMarket        30783594        39.56 ns/op   0 B/op   0 allocs/op
BenchmarkStreamVerifyMarket   3639654       352.1 ns/op  80 B/op   4 allocs/op
```

typed 解码约 `2.9e6` 帧/秒，显著高于 `600000` 帧/秒要求；显式验收测试在同机一次运行达到约 `2.68e6` 帧/秒。

## 验证命令

```bash
go test ./...
go test -race ./...
go vet ./...

# 严格 600k frames/s 回归检查（默认跳过，避免共享机器瞬时负载影响普通测试）
SBE_RUN_PERF=1 GOMAXPROCS=1 go test ./sbe -run TestDecodeThroughputRequirement -count=1 -v

# 单核基准
GOMAXPROCS=1 go test ./sbe -run '^$' -bench='.' -benchtime=1s -benchmem -cpu=1
```

`TestConcurrentMarketCodecRace` 启动 24 个 goroutine，每个执行 128 轮解码、核验、重编码、`Split` 和独立 `StreamDecoder`，并已通过 `go test -race`。
