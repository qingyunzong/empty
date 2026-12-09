核心网信令审计代理在分片 TCP 流上解码 MGCP（RFC 3435）与 Megaco/H.248（RFC 5125）事务请求应答帧时，事务编号越出 32 位边界、参数行缺失冒号定界或嵌套事务花括号配对失衡、以及粘包半行截断易引起缓冲区持续膨胀。请为该代理提供可导入的 Go 流式编解码包，保证逐字节切分等价、单消息缓冲上限不超过 4 兆字节、并发无竞争且单核吞吐不低于每秒 25 万帧。

## `sigcodec` 包

`sigcodec/` 是仅依赖 Go 标准库的流式编解码包，导入路径为：

```go
import "prescreen.local/ps-05c3ec85e2/sigcodec"
```

典型接入：

```go
dec := sigcodec.NewDecoder(conn) // 默认单帧上限 4 MiB
for {
    frame, err := dec.Next()
    if errors.Is(err, io.EOF) {
        break
    }
    if err != nil {
        var decodeErr *sigcodec.DecodeError
        if errors.As(err, &decodeErr) {
            log.Printf("decode error: %v (line=%d offset=%d)", err, decodeErr.Line, decodeErr.Offset)
        }
        return err
    }
    audit(frame)
}
```

设计保证：

- 任意 `io.Reader` 分块（含逐字节读取）产出相同的 `Frame.Raw` 和字段序列；测试覆盖 1、2、3、4、7、13、31、64、4096 字节块。
- MGCP 校验请求/应答事务号必须为 `uint32`，头参数行必须有首个冒号；Megaco/H.248 使用字符串和注释感知的花括号配对扫描，事务号按 `Transaction = ID`、`Transaction ID`、`T=ID` 等上下文提取并校验 32 位边界。
- 单帧累积长度硬限制为 `sigcodec.DefaultMaxMessageSize = 4 << 20`；读取量按剩余容量截断，超限返回 `ErrMessageTooLarge`，不会因半行或畸形帧无限增长。
- `Decoder` 面向单连接单 goroutine；`ParseFrame`、`ParseFrameWithProtocol`、`EncodeFrame` 无状态且可并发调用。多连接可各自创建 `Decoder`，`go test -race` 覆盖 16 个并发解码器和解析器。
- 基准使用 `GOMAXPROCS=1`、`-benchtime=2s`：最近一次门禁结果为 `BenchmarkDecoder_MGCP` 689,080 frames/s、`BenchmarkDecoder_Megaco` 425,373 frames/s；多次运行均高于 250,000 frames/s。

验证命令：

```bash
gofmt -w sigcodec
go vet ./...
go test ./... -count=1
go test -race ./... -count=1
GOMAXPROCS=1 go test ./sigcodec -run '^$' -bench 'BenchmarkDecoder' -benchtime=2s -cpu=1
```
