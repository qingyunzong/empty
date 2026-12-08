# mcodec — Memcached 混合协议增量流式编解码包

`mcodec` 在同一个连接上增量解析 Memcached **二进制协议**与新版 **Meta Text
协议**，面向 TCP 半帧、对抗性头部和高吞吐代理场景设计。

## 能力

- **自动识别**：首字节 `0x80/0x81` 判定二进制，可打印字节判定 Meta Text，
  识别结果在连接生命周期内粘滞（可通过 `Config.Protocol` 强制）。
- **任意切分等价**：`Feed` 接受任意长度片段，`Next` 在帧完整前返回
  `ErrNeedMoreData`；随机切片测试与逐字节喂入均与整包解码字节级等价。
- **二进制全量 Opcode**：覆盖标准命令、全部 24 个 Quiet 变体、Range/TAP/
  SASL/vBucket 以及 1.6 新增的 Meta 二进制 opcode（`0xA0–0xA7`）；未知
  opcode 仍按通用帧解析。
- **Meta 指令还原**：请求（`mg/ms/md/ma/mn/me/de`）与响应
  （`HD/NS/EX/MF/VA/MN/ME/EN`）逐令牌还原，含值标志/布尔标志 arity 校验、
  重复位图检测、非法空白与不可打印字节拒绝。
- **可配置单帧上限**：`Config.MaxFrameSize` 在头部可得时即拦截，且缓冲增长
  仅由实际喂入字节驱动，声明百兆 Value 不会触发巨型分配。
- **零拷贝/零分配热路径**：帧切片指向解码器内部缓冲，解码基准 0 分配。

## 快速上手

```go
d := mcodec.NewDecoder(mcodec.Config{MaxFrameSize: 1 << 20}) // 1 MiB
for {
    n, err := conn.Read(buf)
    if err != nil { log.Fatal(err) }
    if _, err := d.Feed(buf[:n]); err != nil {
        // ErrFrameTooLarge 等致命错误，连接应关闭
    }
    for {
        frame, err := d.Next()
        if errors.Is(err, mcodec.ErrNeedMoreData) { break }
        if err != nil { log.Fatal(err) }
        switch frame.Protocol {
        case mcodec.ProtocolBinary:
            handleBinary(frame.Binary)
        case mcodec.ProtocolMeta:
            handleMeta(frame.Meta)
        }
    }
}
```

帧内容在下次 `Feed/Next` 后失效，需要跨调用保留时使用 `frame.Clone()`。
`Decoder` 非并发安全，按连接分配或通过 `sync.Pool` 复用（见
`TestSyncPoolReuse`）。

## 安全保证

| 攻击/异常 | 行为 |
| --- | --- |
| `key_length + extras_length > total_body_length` | 返回 `ErrBinaryBodyUnderflow`，无整数下溢 |
| 声明 100 MiB Value 但仅少量字节到达 | 头部即返回 `ErrFrameTooLarge`，不预分配 |
| Meta 非法空白/制表/重复/未知令牌 | 对应 `ErrIllegalWhitespace`/`ErrIllegalByte`/`ErrDuplicateFlag`/`ErrUnknownFlag` |
| Value 块缺少 CRLF | `ErrValueTerminator` |

## 验证

- `go test ./... -race`：含 32 worker 并发解码器与 `sync.Pool` 复用竞态检测。
- 原生 fuzz：`go test ./mcodec/ -fuzz FuzzDecoderBinary` 与 `FuzzDecoderMeta`，
  累计数百万随机输入零恐慌。
- 随机切片等价：300 条流 × 8 种切分计划 + 独立参考解析器比对。
- 基准（单核，i7-1360P）：二进制解码约 9000 万帧/秒、Meta 解码约 1100 万
  帧/秒，热路径 `0 allocs/op`，均显著高于 180 万帧/秒目标。

