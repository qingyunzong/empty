广播级流媒体转发网关在解析持续汇入的 MPEG-TS（ISO/IEC 13818-1）188 字节传输流时，现有组件遇到损坏同步字节 0x47、自适应字段长度超过剩余包体空间、传输错误与连续性计数器异常、以及跨包粘连错位时，频繁引发负切片恐慌和节目流失步。

请为该流媒体转发网关在当前仓库实现一个可导入的 Go 编解码包组件（供网关服务直接嵌入调用），处理 MPEG-TS 流式编解码，满足以下验收目标：
1. 准确支持 188 字节定长包头、自适应字段及可选 PCR/扩展标志与载荷的解码、连续性检测与往返编码，对同步字损坏、保留自适应控制值、自适应长度越界、非法填充及截断包稳定拒绝且零恐慌。
2. 连续字节流按整块、随机分片与逐字节输入所得传输包序列和拒绝偏移完全一致，多路节目流并发解码通过竞态检测。
3. 单实例工作内存严格受限于可配置上界（默认不超过四兆字节），单核处理连续混合传输流时吞吐稳定达到每秒三十万包以上，并提供涵盖边界异常、切分等价、并发与性能的测试。

## `mpegts` 包

实现位于 `mpegts/`，导入路径：

```go
import "prescreen.local/ps-9dfa21a9b1/mpegts"
```

网关长连接可使用 pull 式 `Decoder`。它只保留固定大小的读缓冲和至多一个残包，不缓存整条流：

```go
decoder := mpegts.NewDecoder(conn, mpegts.WithMemoryLimit(4<<20))
for {
    packet, err := decoder.Next()
    if errors.Is(err, io.EOF) {
        break
    }
    if err != nil {
        var rejection *mpegts.Rejection
        if errors.As(err, &rejection) {
            log.Printf("reject at %d: %v", rejection.Offset, rejection)
            continue
        }
        return err
    }
    _ = packet.PID
    _ = packet.ContinuityCounter
    _ = packet.Adaptation.PCR
}
```

若网关按网络分片直接推送字节，可使用状态ful 的 `Parser`：

```go
parser := mpegts.NewParser()
events := parser.Feed(chunk)
events = append(events, parser.Flush()...)
```

每个 `Event` 可能是 `EventPacket` 或 `EventRejection`；`Rejection.Offset` 是绝对流偏移。`ContinuityTracker` 按 PID 检测丢包跳号、重复 CC 和 `discontinuity_indicator` 复位，且可在多 goroutine 间共享。

## 验证命令

```bash
gofmt -w mpegts/*.go
go vet ./...
go test ./... -count=1
go test -race ./... -count=1
go test ./mpegts -run TestDecoderThroughput300kPacketsPerSecond -count=1 -v
GOMAXPROCS=1 go test ./mpegts -run '^$' -bench BenchmarkDecoderMixedStream -benchtime=2s
```

测试覆盖畸形同步/控制值/长度/填充/截断的无恐慌拒绝、整包/固定分片/随机分片/逐字节等价、多节目流竞态、内存预算和 30 万包/秒吞吐门槛。
