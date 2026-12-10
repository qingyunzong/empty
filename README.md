微服务响应式网格代理在转发高并发 RSocket TCP 字节流时，原有解析组件遇到二十四位帧长声明小于最小六字节头、流标识最高保留位非零、元数据标志位与元数据长度字段冲突、未闭合分片跟随标志堆积以及半包截断时，频发切片越界崩溃和内存持续增长。

请为该微服务网格代理在当前仓库实现一个可导入的 Go 编解码包组件（供代理服务直接嵌入调用），处理 RSocket 流式编解码，满足以下验收目标：
1. 准确支持建链、请求响应、流请求、保活、背压配额、分片续传与错误帧的解码与往返编码，对非法帧长、保留位非零、流标识与帧类型约束冲突、元数据长度越界及超限未闭合分片稳定拒绝且无恐慌。
2. 连续字节流按整块、随机分片与逐字节输入所得帧序列和拒绝偏移完全一致，多连接并发解码通过竞态检测。
3. 单连接解码器工作内存严格受限于可配置上界（默认不超过四兆字节），单核处理连续混合帧流时吞吐稳定达到每秒二十五万帧以上，并提供覆盖边界异常、分片等价、并发与性能基准的自动化测试。

## 实现位置

`rsocket/` 是仅依赖 Go 标准库的可导入包：

- `rsocket/frame.go`：RSocket 1.0 帧类型、10 位标志、错误码与 `Frame` 模型。
- `rsocket/decode.go`、`rsocket/encode.go`：六字节头、三字节 TCP 24 位长度前缀及各帧载荷的边界检查编解码。
- `rsocket/decoder.go`：任意分块输入的有界流式解码器，错误携带绝对字节偏移 `ProtocolError.Offset`。
- `rsocket/fragment.go`：`FOLLOW` 分片切分、重组、分片数与重组字节预算。
- `rsocket/session.go`：单连接组合入口 `Session.Feed`，同时返回原始帧和重组后的逻辑帧。

导入路径：

```go
import "prescreen.local/ps-0b2ce20908/rsocket"

session := rsocket.NewSession(rsocket.DefaultConfig())
rawFrames, messages, err := session.Feed(chunk)
```

默认配置将单帧长度限制为 1 MiB、单条重组消息限制为 2 MiB；`Config.MaxMemory` 默认为 4 MiB，并会派生更严格的帧长上限。非法长度、保留位、流 ID/类型冲突、元数据越界、超限未闭合分片和半包均返回错误且不会 panic。

## 验证命令

```bash
go test ./... -count=1
go test -race ./... -count=1
go test ./rsocket -run '^$' -bench . -cpu=1 -benchtime=2s
```

当前环境的单核混合流基准 `BenchmarkDecoderMixedStream` 约为每秒 200 万帧以上，显著高于 25 万帧验收线；测试覆盖整块、固定分片、随机分片和逐字节输入的帧序列与拒绝偏移一致性。
