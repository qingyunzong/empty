软件定义广域网映射服务器在解析封装后的 LISP（RFC 9301）控制面消息流时，现有组件遇到记录计数或定位器计数虚高、地址族编码越界、前缀掩码长度超出地址宽度、嵌套递归封装头深度失控以及半包截断时，频发大内存预分配和越界恐慌。

请为该映射服务器在当前仓库用 Go 实现一个可直接导入调用的 LISP 控制消息流式编解码包，满足以下验收目标：
1. 完整支持 Map-Request、Map-Reply、Map-Register、Map-Notify 及封装控制消息的解码与往返编码，对非法消息类型、虚报记录或定位器计数、地址族与掩码长度越界、嵌套封装超限稳定拒绝且零崩溃。
2. 连续字节流按整块、随机切分与逐字节喂入时的输出序列与拒绝位置完全一致，多协程并发解码通过竞态检测。
3. 单解码器工作内存受限于可配置上限（默认不超过四兆字节），单核处理连续混合控制流时吞吐稳定达到每秒二十万帧以上，并提供涵盖边界对抗、分片等价、并发与性能基准的测试。

## 实现：`lisp` 包

仓库根目录下的 `lisp/` 是可直接导入的 Go 包（模块 `prescreen.local/ps-527aba45da`），按 RFC 9301 实现控制面消息编解码。

- 消息类型：Map-Request(1)、Map-Reply(2)、Map-Register(3)、Map-Notify(4)、Encapsulated Control Message(8，含 IPv4/IPv6 + UDP 外层与任意嵌套内层)。
- 入口 API：`Marshal` / `DecodeFrame` 处理自包含数据报；`Decoder` + `Write`/`Next`/`Close` 处理无长度前缀的连续字节流；`DecodeStream` 包装 `io.Reader`。
- 安全模型：所有计数、长度、AFI、掩码与嵌套深度都先对照实际可用字节校验再分配；虚报记录/定位器计数、越界 AFI、超宽掩码、过深封装统一返回 `*FrameError`（带流内绝对拒绝偏移 `Offset`），fuzz 与单字节翻转测试保证零 panic。
- 内存上限：`Config.MaxFrameBytes` 限制单个未完成帧的缓冲，默认 `DefaultMaxFrameBytes = 4 MiB`；`MaxEncapsulationDepth` 默认 4 层。
- 分片等价：整块、随机切分、逐字节喂入产生完全一致的解码序列与拒绝位置（见 `TestChunkingEquivalence`）。
- 并发：每个 `Decoder` 独立无共享，`go test -race` 覆盖多协程并发解码。
- 性能：游标式零信任解析 + 环形偏移缓冲，避免每帧整体 `memmove`；`TestThroughputFloor` 守护 20 万帧/秒门槛，实测混合流约百万帧/秒量级，基准见 `BenchmarkDecodeMixedStream`。

### 常用命令

```sh
go test ./...            # 功能、对抗、分片、并发、性能门槛测试
go test -race ./...      # 竞态检测
go test -bench . ./lisp/ # 性能基准
```
