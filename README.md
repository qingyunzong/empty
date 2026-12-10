# MySQL Binlog v4 流式解码包

`binlog` 是一个只依赖 Go 标准库的 MySQL Binlog v4 事件解码器。它接收任意切分的
字节块，完成帧边界校验、`Format_description_event` 解析、表结构元数据解析、
行事件空值位图解析和 CRC-32 校验。

重点不是“尽量解析”，而是**畸形输入只返回错误，不发生切片越界或 panic**。

## 能力

- 19 字节公共头：校验 `event_size >= 19`、事件大小上限、`next_position`
  与帧大小冲突；可选严格位置连续性检查。
- `FORMAT_DESCRIPTION_EVENT`：校验 binlog v4、头长度、post-header 长度表，
  并自动识别 CRC-32。
- `TABLE_MAP_EVENT`：校验列数、类型、metadata 长度闭合、每个类型的 metadata
  宽度、表级 null bitmap。
- `WRITE/UPDATE/DELETE_ROWS_EVENT` v1/v2：校验列存在位图、更新位图、行级
  null bitmap 尾位、列数一致性、逐列值边界。
- CRC-32：使用 IEEE 多项式，覆盖含 19 字节公共头的完整帧。
- 任意字节切分：事件可跨任意 `Feed` 边界；事件对象持有自己的帧字节。
- 常见列类型：整数、浮点、日期时间、`TIMESTAMP2`/`DATETIME2`/`TIME2`、
  `VARCHAR`/`VAR_STRING`/`CHAR`、`BIT`、`NEWDECIMAL`、`ENUM`/`SET`、
  `BLOB`、`JSON`、`GEOMETRY`。

## 使用

```go
import binlog "prescreen.local/ps-4d3ab0856c"

d := binlog.NewDecoder()

for {
    n, readErr := conn.Read(buf)
    events, err := d.Feed(buf[:n])
    for _, ev := range events {
        switch e := ev.(type) {
        case *binlog.FormatDescriptionEvent:
            _ = e.ChecksumEnabled
        case *binlog.TableMapEvent:
            _ = e.Database
            _ = e.Table
        case *binlog.RowsEvent:
            // WRITE/DELETE 使用 e.Rows；UPDATE 使用 e.Updates。
            _ = e.Table
        }
    }
    if err != nil {
        // errors.Is(err, binlog.ErrChecksum) 等。
        break
    }
    if readErr != nil {
        break
    }
}
```

不保留事件时可用回调接口，减少事件切片分配：

```go
err := d.FeedEach(chunk, func(ev binlog.Event) error {
    rows, ok := ev.(*binlog.RowsEvent)
    if ok {
        _ = rows.Kind
    }
    return nil
})
```

一次解码完整文件：

```go
events, err := binlog.Decode(data)
```

## 选项

```go
d := binlog.NewDecoder(
    binlog.WithMaxEventSize(64<<20),
    binlog.WithMaxColumns(4096),
    binlog.WithChecksumMode(binlog.ChecksumAuto),
    binlog.WithStrictPositions(true),
    binlog.WithStartPosition(4),
)
```

- `ChecksumAuto`：从 FDE 自动识别并逐事件校验 CRC-32，默认值。
- `ChecksumRequired`：要求 FDE 和普通事件都带 CRC-32。
- `ChecksumDisabled`：仍按 FDE 识别并剥离 CRC trailer，但不计算/比对 CRC。
  用于希望跳过校验成本、又需要正确解析事件的场景。
- `StrictPositions`：默认只检查 `next_position >= event_size`；开启后按源文件
  位置检查整个流，并在 `ROTATE_EVENT` 后重新锚定。

## 错误与恢复

错误可用 `errors.Is` 判断：

`ErrShortHeader`、`ErrEventSize`、`ErrNextPosition`、`ErrPositionGap`、
`ErrTruncated`、`ErrFormatDescription`、`ErrPostHeaderTable`、`ErrTableMap`、
`ErrColumnMetadata`、`ErrUnsupportedType`、`ErrRows`、`ErrNullBitmap`、
`ErrMissingTableMap`、`ErrChecksum`、`ErrChecksumMissing`。

- 帧大小本身不可信（小于 19 或超过上限）属于不可恢复错误，解码器保持失败状态，
  需要调用 `Reset`。
- 帧大小可信但 CRC 或事件体错误时，该帧已被消费；调用方可选择继续 `Feed`
  下一帧，或自行停止同步。
- `Feed` 返回的事件持有独立字节，不依赖解码器内部缓冲区。
- `Decoder` 不是并发安全的；不同 goroutine 使用独立 `Decoder`。

## 验证

```bash
go test ./...
go test -race ./...
go test -run '^$' -fuzz FuzzDecoderNoPanic -fuzztime 30s .
go test -run TestThroughputFloor -count=1 -v .
go test -bench BenchmarkDecodeRows -run '^$' -count=3 .
```

测试包含逐字节投喂、随机切分、CRC 破坏、FDE 表越界、metadata 不闭合、
null bitmap 尾位非法、截断值、严格位置跳变和随机畸形流 fuzz。基准流包含
FDE、TableMap 和连续双行 WRITE_ROWS_V2 事件。

本机（i7-1360P，Go 1.27）实测单核约 1.0–1.1M events/s，
`BenchmarkDecodeRows` 约 1.2–1.5M events/s；测试中的硬性下限为
450K events/s。
