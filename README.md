智慧水电气计量汇聚网桥在 TCP 串行透传字节流上旁路解析 EN 13757 M-Bus（Meter-Bus）长帧、短帧与控制帧时，频繁在双长度核对与数据记录块（DIF/VIF）边界处失同步：异常仪表流量常在长帧起头伪造彼此不等的两份长度字节、缺失第二次起始标识或结束哨兵、篡改八位累加校验和，或在可变数据记录块中借连续扩展位制造无限 DIF/VIF 链条导致切片越界。请提供零外部依赖的可导入 Go 流式编解码包，确保任意逐字节切分完全等价、严密校验帧结构与数据记录块边界、通过并发竞态验证，工作内存有界且单核吞吐不低于每秒 55 万帧。

## `mbus` 子包

零外部依赖（仅标准库）的 EN 13757 M-Bus 流式编解码包，位于 `mbus/`。

- 支持控制帧 `E5`、短帧 `10 C A CS 16`、长帧 `68 L L 68 ... CS 16`。
- 逐字节状态机：任意 `Write`/`WriteByte` 切分对同一字节序列产生完全相同的帧与错误序列（含 fuzz 等价性测试）。
- 严密校验：双长度字节一致性、长度取值范围、第二起始字符、八位累加校验和、结束哨兵；违例后自动重同步且不丢字节。
- 有界 DIF/VIF 解析：扩展链长度上限 `MaxRecordChains`、记录数上限 `MaxRecords`，所有切片均做载荷边界检查，杜绝无限链条与越界。
- 工作内存全部预分配且有界，热路径零堆分配；本机短帧解码约 2300 万帧/秒（门槛 55 万）。

### 快速使用

```go
import "prescreen.local/ps-1a7ea8d34f/mbus"

dec := mbus.NewDecoder(
    mbus.WithRecordParsing(),
    mbus.WithFrameHandler(func(f *mbus.Frame) {
        // f 的底层切片复用内部缓冲，仅在回调内有效；需要留存用 f.Clone()
        _ = f.Type()
    }),
    mbus.WithErrorHandler(func(e *mbus.FrameError) {
        // 结构性错误或校验和错误，Offset 为流中确定性字节位置
        _ = e.Offset
    }),
)

// 可从 TCP 连接逐块喂入，逐字节喂入结果完全一致
n, err := dec.Write(tcpChunk)

// 编码
raw, err := mbus.MarshalFrame(mbus.FrameLong, payload) // C A [user data]
```

### 验证

- `go test ./...` 功能与边界测试
- `go test -race ./...` 并发竞态验证
- `go test -fuzz=FuzzDecoderStreamingEquivalence -fuzztime=30s ./...` 流式等价性 fuzz
- `go test -bench=. -benchmem ./...` 基准与零分配核对
- `go test -run TestThroughput550kFramesPerSecond -v ./...` 吞吐门槛
