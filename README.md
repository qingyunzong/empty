# Hazelcast Open Binary Client 流式编解码组件

模块 `prescreen.local/ps-e746b2c27a` 提供可直接嵌入代理服务的 Go 包
`hzcodec`，用于 Hazelcast 开放二进制客户端协议（Open Binary Client Protocol）
的流式帧编解码。

## 线路格式

每个帧以固定 **6 字节头**开头，后接内容：

| 偏移 | 长度 | 含义 |
| --- | --- | --- |
| 0 | 4 | 大端 `uint32` 帧总长度（含头部，最小 6） |
| 4 | 2 | 大端 `uint16` 帧标志位 |

标志位：

- `FlagBegin`（`0x0001`）：嵌套成组起始，空内容，单独出现
- `FlagEnd`（`0x0002`）：嵌套成组结束，空内容，单独出现
- `FlagFinal`（`0x0004`）：消息最后一帧，只能出现在内容帧
- `FlagUnfragmented`（`0x0008`）：未分片消息的初始帧

一条消息由若干帧组成，并以带 `FlagFinal` 的帧结束；begin/end 标记帧必须
成对且嵌套深度受限。

## 快速使用

```go
import "prescreen.local/ps-e746b2c27a/hzcodec"

// 编码
wire, err := hzcodec.EncodeMessage(hzcodec.Message{
    hzcodec.NewFrame(hzcodec.FlagUnfragmented, []byte("init")),
    hzcodec.BeginFrame(),
    hzcodec.NewFrame(0, []byte("nested")),
    hzcodec.EndFrame(),
    hzcodec.NewFrame(hzcodec.FlagFinal, []byte("tail")),
})

// 解码：每条连接持有一个 Decoder，可任意分块喂入
dec, _ := hzcodec.NewDecoder(
    hzcodec.WithMaxMessageSize(4<<20), // 默认 4 MiB
    hzcodec.WithMaxDepth(100),         // 默认 100
)
msgs, accepted, err := dec.Write(chunk) // 整段、随机切分、逐字节结果等价
if err := dec.Close(); err != nil {      // 半包/未结束消息 -> ErrTruncated
    // ...
}
```

编码器另提供 `EncodeInto`（复用调用方缓冲）与 `StreamEncoder`（写入
`io.Writer`，可并发复用）。

## 拒绝与稳定性

解码器对以下对抗输入稳定拒绝（返回包裹哨兵错误的 `*hzcodec.Error`，含绝对
流偏移 `Offset`），且不会 panic：

- 帧声明长度 `< 6` 或超过消息上限：`ErrFrameLength`
- 未知标志位 / 非法标志组合（如 begin 携带 final、第二帧带 unfragmented）：`ErrFlags`
- 空帧标记滥用（标记帧带内容、内容帧零载荷）：`ErrEmptyFrame`
- begin/end 不成对、final 时仍有未闭合分组：`ErrGroup`
- 嵌套深度超限：`ErrDepth`
- 消息尺寸超限：`ErrMessageSize`
- 流结束时头部/内容截断或消息未闭合：`ErrTruncated`

出错后解码器进入 poisoned 状态，后续 `Write`/`Close` 持续返回同一错误；
`Reset` 可复用实例。拒绝位置与输入切分方式无关。

## 内存模型

- 单个累积缓冲 `raw` 的容量恒不超过 `MaxMessageSize`（默认 4 MiB），扩容按
  精确尺寸分配，不会过度申请。
- 帧元数据为每帧定长的两个并行切片（`uint32` 偏移 + `uint16` 标志）。
- 消息发出后未解析尾部移动到精确尺寸的新缓冲，已完成消息的支撑数组移交
  给调用方，解码器内部不再保留。
- 因此单实例工作内存随上限严格收敛，恶意半包/超深输入不会导致内存暴涨。

## 测试

```bash
go test ./...                 # 功能、畸形对抗、分片等价、内存上限
go test -race ./...           # 多连接并发竞态检测
go test -fuzz=FuzzDecoder ./hzcodec   # 模糊对抗
go test -bench . ./hzcodec    # 编解码吞吐基准
go test -run TestDecodeThroughputGate -v ./hzcodec
```

覆盖范围：帧类型往返、畸形对抗（非法帧长/标志/空帧/分组/深度/尺寸/截断）、
整段/随机/逐字节分片等价（含畸形流拒绝位置等价）、32 路并发解码与共享编码器
竞态、工作内存上限、以及单核算力下混合帧流吞吐门禁（目标 ≥ 250,000 帧/秒，
实测约 40–70 万帧/秒；`-race` 下自动跳过该绝对值门禁）。
