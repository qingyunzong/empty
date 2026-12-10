# natswire

可直接导入调用的 NATS 混合线协议流式编解码包，覆盖客户端与服务端双向指令。

## 能力

- 完整支持 `CONNECT`、`INFO`、`PUB`、`HPUB`、`SUB`、`UNSUB`、`MSG`、`HMSG`、
  `PING`/`PONG`、`-ERR` 与 `+OK` 的解码与往返编码。
- 严格拒绝：超长控制行、非法主题与通配符误用、HPUB/HMSG 头长大于总长、
  缺失定界 CRLF、负长度或非十进制参数、超限载荷，全部以 `*ProtocolError`
  返回而不触发 panic，并记录基于累计字节流的绝对拒绝偏移。
- 分片等价：解析是累计字节流的纯函数，整块、随机分片、逐字节输入得到完全
  相同的指令序列与拒绝点；载荷按声明长度定界，绝不扫描载荷内部换行。
- 单连接缓存受 `Config` 严格约束，默认控制行 4 KiB、载荷与缓冲上限各 4 MiB。
- 零拷贝：`Message.Data`/`Header`/`JSON` 别名解码器缓冲，跨调用保留用 `Clone`。

## 用法

```go
import "prescreen.local/ps-948f56d895/natswire"

dec, _ := natswire.NewDecoder(natswire.DefaultConfig())
err := dec.Feed(chunk, func(m *natswire.Message) {
    switch m.Op {
    case natswire.OpMsg:
        handle(m.Subject, m.Data)
    }
})
var pe *natswire.ProtocolError
if errors.As(err, &pe) {
    log.Printf("reject op=%s offset=%d kind=%d", pe.Op, pe.Offset, pe.Kind)
}

wire, err := natswire.Encode(&natswire.Message{
    Op: natswire.OpPub, Subject: "foo", Reply: "inbox.1", Data: payload,
})
```

每个连接使用独立 `Decoder`；`Decoder` 本身非并发安全，多连接并行即无共享状态。

## 测试与基准

- `go test ./...`：往返编码、边界对抗、拒绝点稳定性、切分等价、并发与上限测试。
- `go test -race ./...`：多连接并发竞态检测。
- `go test -run TestThroughputFloor -v`：单核混合流吞吐下限（目标 25 万帧/秒）。
- `go test -bench=. -benchmem`：混合流、逐字节最坏情况与单帧往返基准。
- `go test -fuzz=FuzzDecoderNoPanic -fuzztime=30s`：随机字节流零恐慌与分片等价。
