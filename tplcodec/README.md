# tplcodec

面向高频分发总线的零堆分配流式模板解析包。处理“紧致固定字段头 + 嵌套重复组 +
变长字段”的小端二进制报文流，所有外部声称的长度、计数都在实际可用字节上做
前置校验，恶意输入只产生哨兵错误，不产生切片越界恐慌。

## 线格式

```
帧 Frame
  [0:2]   前导码              0xA5 0x5A
  [2:6]   frameLength uint32  整帧字节数（含前导码与长度字段）
  [6:8]   templateID uint16
  [8:10]  schemaID   uint16
  [10:12] version    uint16
  [12:14] 保留字段   uint16
  [14:..] 消息体 Body
```

消息体按 SBE 风格排列：

1. 根定长块，恰好 `Template.BlockLength` 字节；
2. 按声明顺序排列的重复组，每组以维度头
   （条目 `blockLength uint16` + `count uint32`，共 6 字节）起始，随后是
   `count` 个条目；每个条目依次包含定长字段块、嵌套重复组、变长字段；
3. 根变长字段，每个字段以 `uint16` 长度前缀起始。

## 三层安全防御

- **重复组乘法预算**：`groupBudget` 不直接计算 `count*blockLength`，而用
  `count <= remaining/block` 的整除恒等式同时检测 32 位计数溢出与预算不足，
  返回 `ErrGroupBudget`。
- **区块长度下限**：进入任一条目前先比较线上 `blockLength` 与模板最小尺寸，
  小于下限立即返回 `ErrBlockTooShort`，字段读取不会先越界。
- **跨边界声明校验**：定长字段、组维度头、变长长度前缀和变长内容都在读取前
  校验区间，跨帧/跨块返回 `ErrFieldOutOfBounds`、`ErrTruncatedGroup` 或
  `ErrVarDataOutOfBounds`。

## 流式半包恢复

- `Decoder` 内部只有一块构造时一次性分配的 `[MaxFrameSize]byte` 数组，
  `Write`/`Next` 热路径零堆分配。
- 帧未到齐时保留分片，后续 `Write` 补齐后 `Next` 即可成帧；支持任意分片大小，
  包括逐字节输入。
- 前导码被分片切开时保留首字节；垃圾数据在再同步时丢弃，遇到下一个前导码后
  自动恢复，单帧错误不会中断整个流。
- 超过 `MaxFrameSize`（64 KiB）的帧返回 `ErrFrameTooLarge` 并跳到下一前导码；
  已缓冲完整帧时写入返回 `ErrBufferFull`，调用 `Next` 排空后重试同一分片。

## 使用方式

```go
schema := tplcodec.NewSchema(42)
err := schema.Register(tplcodec.Template{
    ID:          7,
    BlockLength: 9,
    Fields: []tplcodec.FieldSpec{
        {ID: 1, Name: "price", Offset: 0, Type: tplcodec.TypeU64},
        {ID: 2, Name: "side",  Offset: 8, Type: tplcodec.TypeI8},
    },
    VarFields: []tplcodec.VarFieldSpec{{ID: 3, Name: "symbol"}},
})

d := tplcodec.NewDecoder(schema, myVisitor{})
for {
    n, err := conn.Read(buf)
    if _, werr := d.Write(buf[:n]); errors.Is(werr, tplcodec.ErrBufferFull) {
        for d.Next() { // 排空已完整的帧后重试写入
        }
        _, _ = d.Write(buf[:n])
    }
    for d.Next() {
    }
    if err := d.Err(); err != nil {
        log.Warn("skip malformed frame", "error", err) // 流已自动再同步
    }
}
```

`Visitor` 回调拿到的字节切片复用解码器内部数组，仅在当次回调内有效；
需要留存值请复制标量或字节内容。嵌入 `NoopVisitor` 可只实现关心的回调。

## 验证

- `go test -race ./...`：竞态检测下全量用例通过，8 个 worker 共享只读
  `Schema`、各自持有独立 `Decoder` 并发解码。
- `go test -run TestDecodeAllocatesNothing`：`testing.AllocsPerRun` 断言
  解码路径每帧 0 次堆分配。
- `go test -fuzz=FuzzDecoder -fuzztime=25s`：百万级随机字节流无恐慌、
  缓冲不超过 `MaxFrameSize`。
- 基准（i7-1360P）：平坦帧约 116 ns/帧、嵌套组帧约 0.8–1.3 µs/帧，
  全部 `0 B/op, 0 allocs/op`；恶意超大计数拒绝约 100 ns。
