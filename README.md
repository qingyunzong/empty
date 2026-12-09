# HART 流式编解码包

`hart` 包用于在化工仪表采集网桥中从串口半包字节流增量解析 HART 帧，并将 HART 帧编码回完整字节流。

## 能力

- 识别 2–20 个 `0xFF` 前导，自动丢弃前导粘连噪声并重新同步。
- 支持短帧、长帧定界符和五字节扩展地址。
- 强制响应帧字节计数至少包含响应码与状态两个字节。
- 使用从定界符到载荷的 XOR 纵向奇偶校验。
- `Decoder.Write` 接受任意切片边界；逐字节输入与任意分块输入结果等价。
- 解码热路径使用固定数组，无堆分配、无全局可变状态、无锁。
- 每个 goroutine 持有独立 `Decoder` 即可并发运行，不存在共享数据竞争。
- 当前环境基准约 2,800–2,900 万短帧/秒，满足 30 万帧/秒目标。

## 流式解码

```go
decoder := hart.NewDecoder(
    func(frame hart.Frame) {
        current := frame.Clone() // 回调外保留帧时必须复制
        _ = current
    },
    func(err error) {
        // 坏帧已丢弃，解码器会继续寻找下一组前导。
        _ = err
    },
)

for {
    n, err := serialPort.Read(buffer)
    if err != nil {
        return err
    }
    if _, err := decoder.Write(buffer[:n]); err != nil {
        return err
    }
}
```

回调中的 `Frame.Address` 和 `Frame.Data` 复用解码器内部数组，只在回调期间有效；需要异步投递时调用 `Frame.Clone`。

## 编码与往返

```go
frame := hart.Frame{
    Preamble:  hart.DefaultPreamble,
    Delimiter: hart.LongResponse,
    Address:   []byte{0x80, 0x12, 0x34, 0x56, 0x78},
    Command:   3,
    Data:      []byte{0x00, 0x00, 0x04},
}

wire, err := frame.MarshalBinary()
if err != nil {
    return err
}

decoded, err := hart.ParseFrame(wire)
if err != nil {
    return err
}

again, err := decoded.MarshalBinary()
// bytes.Equal(wire, again) == true
```

高频编码可复用缓冲区，避免分配：

```go
buffer := make([]byte, 0, hart.MaxEncodedSize)
buffer, err = frame.MarshalBinaryTo(buffer[:0])
```

## 验证

- `go test ./...`
- `go test -race ./...`
- `go test -run '^$' -bench . -benchmem ./hart`
