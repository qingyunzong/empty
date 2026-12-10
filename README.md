# wsframe

`wsframe` 是零外部依赖的 RFC 6455 WebSocket 流式帧编解码与消息重组包。

## 安全语义

- 按 `io.Reader` 实际返回的任意字节切分增量解析，逐字节输入与一次性输入结果一致。
- 强制客户端帧必须带掩码、服务端帧必须不带掩码，避免掩码状态混淆。
- 拒绝非零 RSV、保留 opcode、非最短 payload 长度编码和非法分片状态。
- 控制帧必须 FIN 且 payload 不超过 125 字节，Close 状态码和原因字符串单独校验。
- 文本消息使用增量 UTF-8 状态机，跨分片切断的多字节字符在消息结束前持续跟踪，截断或非法序列返回 `ErrUTF8`。
- 帧和消息 payload 均有显式上限；解码器不会按不可信 64 位长度预先分配内存。

## 快速使用

```go
import "prescreen.local/ps-264d123e35"

decoder, err := wsframe.NewDecoder(conn, wsframe.Config{
    Direction:       wsframe.ClientToServer,
    MaxFramePayload: 1 << 20,
    MaxMessagePayload: 4 << 20,
})
if err != nil {
    return err
}

frame, err := decoder.ReadFrame()
if err != nil {
    return err
}
```

需要在控制帧穿插时分片重组消息时使用 `Reassembler`：

```go
reassembler, err := wsframe.NewReassembler(conn, cfg)
if err != nil {
    return err
}

for {
    event, err := reassembler.ReadEvent()
    if err == io.EOF {
        break
    }
    if err != nil {
        return err
    }
    switch event.Kind {
    case wsframe.ControlEvent:
        handleControl(event.Frame)
    case wsframe.MessageEvent:
        handleMessage(event.Message)
    }
}
```

`Encoder` 根据方向自动执行掩码规则，并保证最短长度编码。单个 `Encoder` 可被多个 goroutine 并发使用；单个 `Decoder` 或 `Reassembler` 代表一条连接，应由固定 goroutine 读取。

## 验证

```sh
go test ./...
go test -race ./...
go test -run '^$' -bench=. -benchmem ./...
```

当前环境基准显示 `Decoder.ReadFrame` 约 3,900 万–4,300 万帧/秒、零分配，显著高于每秒 55 万帧的目标；实际速率会随 CPU 和输入读取器变化。
