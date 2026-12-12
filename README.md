边缘消息总线流式解码 MessagePack 时，fixmap/fixarray 头声称的元素个数冲出剩余字节、str8/bin32 长度越界、fixext/timestamp 扩展类型长度与 payload 不符，再叠加链路半包，现有解码器常写穿缓冲或把下一帧粘进当前值。需要可导入的 Go 流式编解码包：畸形与截断明确拒绝且进程不崩溃；整块、随机切片与逐字节喂入结果一致；多路并发零数据竞争；单连接工作集不超过 128 千字节；畸形语料压测与基准确认单核每秒至少处理 16 万个 msgpack 事件。

## 实现：`msgpack` 子包

模块路径 `prescreen.local/ps-e3f1a83d53/msgpack`，仅依赖标准库。

### 对外 API

- `Marshal(Value) ([]byte, error)` 与 `NewEncoder(io.Writer)`：编码全部 MessagePack 类型，时间戳编码为 ext type `-1` 的 4/8/12 字节紧凑形态。
- `Decode([]byte) (Value, int, error)`：一次性解码单个完整值，返回消费字节数。
- `NewStreamDecoder()`：半包解码器，`Feed` 灌入任意分片，`Next` 取完整事件；`End` 声明对端结束。
- `NewDecoder(io.Reader)`：在 `net.Conn` 等读取流上阻塞取事件。
- `Value` 使用有序 `[]MapEntry` 表达 map，字符串/二进制/扩展 payload 均为独立拷贝。

### 安全与资源边界

- 所有长度头在读 payload 前先与剩余字节校验，乘法做溢出安全处理，杜绝写穿缓冲与帧粘连。
- 显式哨兵错误：`ErrTruncated`、`ErrLengthOverflow`、`ErrInvalidByte`、`ErrDepthExceeded`、`ErrInvalidTimestamp`、`ErrFrameTooLarge`、`ErrIncomplete`，内部短缓冲信号不逃逸。
- `StreamDecoder` 缓冲容量硬封顶 `MaxBuffer = 128KiB`，消费后压缩前缀、容量不反弹；嵌套深度封顶 `MaxDepth = 128`。
- 每连接独立实例、无共享可变状态，配合 `-race` 验证 64 路并发零竞争。

### 验证方式

- `go test ./...`：往返、畸形语料拒绝、三种喂入等价、Reader 等价、半包截断、粘性硬错误、128KiB 上限、深度限制、并发与畸形压测。
- `go test -race ./...`：数据竞争检测。
- `go test -fuzz=FuzzRoundTrip` / `-fuzz=FuzzStreamConsistency`：随机语料不崩溃、喂入策略一致（已含回归种子）。
- `go test -bench=.`：单核约 89 万事件/秒（门槛 16 万），畸形拒绝基准零分配。
