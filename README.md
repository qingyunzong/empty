流量工程路径计算控制器北向网关解码 PCEP（RFC 5440）TCP 二进制协议消息时，十六位消息总长低于公共对象四字节最小头、Object Length 未按四字节对齐、以及显式路由对象 ERO 内嵌变长子对象与消息总长发生冲突会破坏路径求解状态。请构建可导入的 Go PCEP 消息编解码校验包，完整验证公共头、RP/LSPA 对象链与子对象严格边界。多协程并发与恶意分片输入下零恐慌与零数据竞争，单核每秒解析 120 万条路径消息。

## 实现

核心包位于 `pcep/`，导入路径为 `prescreen.local/ps-d9249f2dc1/pcep`；模块根路径 `prescreen.local/ps-d9249f2dc1` 也提供同名 `pcep` 别名层。实现仅使用 Go 标准库，`go.mod` 保持 `go 1.22`。

```go
import "prescreen.local/ps-d9249f2dc1/pcep"

// 完整对象模型；data 必须是一个完整 PCEP 帧。
msg, err := pcep.Parse(data)

// PCReq 专用严格视图：Message-Type=3，且必须包含 RP 与 END-POINTS。
req, err := pcep.ParsePathRequest(data)

// 网关热路径：紧凑值结构，一次性解析约 2.8–4.4M msg/s。
pm, err := pcep.ParsePathMessage(data)

// 每个工作 goroutine 复用一个结果对象时，约 6.5–9.5M msg/s、0 次分配。
var reused pcep.PathMessage
err = pcep.DecodePathMessage(&reused, data)

// 只做严格边界和固定字段校验，不构造对象图，约 16M/s、0 次分配。
err = pcep.Validate(data)
```

TCP 分片可直接使用 `pcep.NewReader(conn).ReadMessage()`，它通过 `io.ReadFull` 处理任意读取边界；已有读缓冲时使用 `pcep.NewStreamDecoder().Feed(chunk)`。`Reader` 和 `StreamDecoder` 表示单连接状态，不应在多个 goroutine 间共享；`Parse`、`Validate`、`ParsePathMessage` 等纯函数可被任意多协程并发调用。

## 校验边界

- 公共头：至少 4 字节；Version 必须为 1（首字节高 3 位为 `001`）；16 位 Message-Length 必须 `>= 4` 且不得短于实际输入；`Parse` 拒绝声明长度后的尾随字节。
- 对象链：每个对象至少有 4 字节公共头；Object-Length 必须 `>= 4` 且为 4 的倍数；`对象起点 + Object-Length` 不得越过 Message-Length。
- RP：class `2`、type `1`，固定体至少 8 字节，解析 RP-ID、Flags、Reserved 与可选 TLV；`ParsePathRequest` 拒绝 RP-ID `0`。
- END-POINTS：class `4`，IPv4 type `1` 固定体 8 字节，IPv6 type `2` 固定体 32 字节。
- LSPA：class `9`、type `1`，固定体 16 字节，解析三组亲和掩码、Setup/Holding Priority、L/E 标志及可选 TLV；优先级必须在 `0..7`。
- ERO/IRO/RRO：class `7/10/8`、type `1`；逐个子对象读取 Type/Length，先验证 `Length >= 2` 且完整落在 Route 对象内，再验证四字节对齐和已知 IPv4/IPv6/Unnumbered/AS 子对象的固定长度与前缀范围。
- TLV：Type/Length 与 value、四字节对齐 padding 均不得越过所属对象。
- 所有越界、截断、对齐和语义错误返回 `*pcep.Error`（可用 `errors.As` 识别 `pcep.ErrInvalid`），解析器不使用会因恶意长度触发的无边界切片。

## 编码与测试

`pcep.EncodePCReq(pcep.RequestConfig{...})` 可生成对齐的 PCReq；`RP.MarshalObject`、`Endpoints.MarshalObject`、`LSPA.MarshalObject`、`Route.MarshalERO` 和 `EncodeMessage` 提供低层编码。测试覆盖合法往返、全部指定畸形边界、字节级/随机分片、双帧累积、16 goroutine 并发解析和 Go Fuzz。

```sh
go test ./...
go test -race ./...
go test ./pcep -fuzz=FuzzParse -fuzztime=20s
GOMAXPROCS=1 go test ./pcep -run='^$' \
  -bench='BenchmarkValidate|BenchmarkParsePathMessageCompact|BenchmarkDecodePathMessageReused' \
  -benchtime=1s -cpu=1
```

在当前容器（Go 1.27.1、`GOMAXPROCS=1`、68 字节含 RP/END-POINTS/LSPA/两个 ERO hop 的样例）中，稳定基准为 `BenchmarkValidate` 约 16–19M ops/s（0 allocs）、`BenchmarkParsePathMessageCompact` 约 2.8–4.4M ops/s（1 alloc）、`BenchmarkDecodePathMessageReused` 约 6.5–9.5M ops/s（0 allocs），满足单核 120 万条/秒目标并保留数倍余量。
