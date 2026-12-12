# tracebatch

`tracebatch` 是模块根目录下的 Go 包，为可观测性采集代理提供二进制追踪跨度批次的流式编码、解码、校验与无损重编码能力。仅使用 Go 标准库，模块路径为 `prescreen.local/ps-4dc6edbc18`，Go 版本要求 1.22+。

## 快速使用

```go
import tracebatch "prescreen.local/ps-4dc6edbc18"

batch := &tracebatch.Batch{Spans: []tracebatch.Span{
    {
        TraceID:      tracebatch.TraceID{1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16},
        SpanID:       1001,
        ParentSpanID: 0,
        StartTime:    1_700_000_000_000_000_000,
        EndTime:      1_700_000_000_000_001_234,
        Name:         "http.server",
        Attributes: []tracebatch.Attribute{{
            Key:   "http.method",
            Value: tracebatch.Value{Type: tracebatch.ValueString, String: "GET"},
        }},
    },
}}

encoded, err := tracebatch.Encode(batch)
if err != nil {
    return err
}

decoded, err := tracebatch.Decode(encoded)
if err != nil {
    // errors.Is(err, tracebatch.ErrDuplicateSpanID) 等可分类失败原因。
    return err
}
```

任意 `io.Reader` 都可以按任意字节块、甚至每次 1 字节喂入：

```go
decoder := tracebatch.NewDecoder(conn, tracebatch.WithMaxSpans(1_000_000))
for {
    span, err := decoder.NextSpan() // 或使用 DecodeBatch / ForEachSpan / StreamSpans
    if errors.Is(err, io.EOF) {
        break
    }
    if err != nil {
        return err
    }
    _ = span
}

stats, err := tracebatch.StreamSpans(conn, func(span tracebatch.Span) error {
    return forward(span)
})
```

`Reencode(r, w)` 会流式解析并写出规范批次；`Encode` 后再 `Decode`、或把同一输入按整块与逐字节切分解码，得到的 `Batch` 严格相等，规范重编码字节也一致。

## 二进制格式

- 批次头固定 10 字节：魔数 `TRB1`（4 字节）、版本 `1`（1 字节）、保留标志 `0`（1 字节）、跨度数量小端 `uint32`（4 字节）。
- 跨度固定头 56 字节：16 字节 TraceID、8 字节 SpanID、8 字节 ParentSpanID、8 字节 StartTime、8 字节 EndTime、4 字节 Name 长度、4 字节 Attribute 数量，均为小端。
- Name 为 UTF-8 字节；每个属性依次为 4 字节 Key 长度、Key、1 字节 Value 类型、类型相关值。
- 值类型：`String`/`Bytes` 带 4 字节长度；`Int64`/`Float64` 固定 8 字节；`Bool` 为严格 `0/1`。
- 一个流可串联多个批次；`Decode` 要求输入恰好是一个完整批次，`DecodeAll`/`StreamSpans`/`Reencode` 处理到干净 EOF。

## 安全与校验

默认限制可通过 `Option` 调整：

- 单批次最多 `1,000,000` 个跨度。
- Span Name、Attribute Key 默认最大 64 KiB。
- String/Bytes 属性值默认最大 1 MiB。
- 单跨度最多 128 个属性，单跨度声明变量载荷累计默认不超过 2 MiB。
- 所有长度先与上限和剩余需求比较，再分配；非法魔数/版本/标志/值类型/布尔编码、非 UTF-8 文本、越界长度、超长字段、计数超限、尾部截断和底层读错误均返回 `*tracebatch.DecodeError`，并可用 `errors.Is` 匹配 `ErrTruncated`、`ErrLengthOutOfRange`、`ErrFieldTooLong`、`ErrDuplicateSpanID`、`ErrParentCycle`、`ErrTimestampInversion` 等哨兵。
- 默认执行重复 SpanID、时间倒挂和父子环校验。环路检测使用增量 DSU；未知父 ID（可能属于其他批次或已采样丢弃）不会被误判为环。
- 解析器不基于攻击者声明的总长度分配整块内存；`StreamSpans` 和 `Reencode` 不保留完整批次，只保留有界字段缓冲和精确图校验索引。

## 测试与压测

```bash
go test ./...
go test -race ./...
go vet ./...
go test -fuzz=FuzzDecodeStreaming -fuzztime=20s .
go test -run '^$' -bench '.' -benchtime=3x .
```

仓库包含任意分片等价、全前缀截断、畸形长度、非 UTF-8、重复 ID、自环/多节点环/前向引用环、时间倒挂、随机字节无 panic、DSU 随机差分和模糊测试。百万跨度基准位于 `bench_test.go` 与 `attr_bench_test.go`；在开发机 Go 1.27/linux-amd64 上，多次 `-benchtime=3x` 复测中，无属性百万批次块解码约为 0.35–0.49 µs/跨度，流式回调约为 0.31–0.35 µs/跨度，含短名称和一个字符串属性并启用 UTF-8 校验的负载约为 0.54–0.70 µs/跨度，均低于 1 µs。
