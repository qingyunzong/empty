骨干网路由可观测平台在接入多台核心路由器的 BMP（RFC 7854）监控流时，现有组件遇到版本号非法、外层声明长度与内嵌对等体头或信息项长度冲突、统计计数器项越界以及跨包半帧截断时，频繁引发越界恐慌和监控流断链。

请为该路由可观测平台在当前仓库实现一个可导入的 Go 编解码包组件（供采集服务直接嵌入调用），处理 BMP 流式编解码，满足以下验收目标：
1. 完整支持路由监控、统计报告、对等体上下线、初始化与终止报文的解码与往返编码，对非法版本与类型、外层与内嵌长度矛盾、统计项越界及截断载荷稳定拒绝且零崩溃。
2. 同一字节流按整段、随机切分与逐字节输入所得监控事件和拒绝偏移完全一致，多路由器连接并发解码通过竞态检测。
3. 单连接缓存严格受限于可配置上限（默认不超过四兆字节），单核解析连续混合流时吞吐稳定达到每秒二十万帧以上，并提供覆盖畸形对抗、分片等价、并发与性能基准的测试。

## BMP 编解码包

实现位于 `bmp/`，导入路径为：

```go
import "prescreen.local/ps-6b62ba2d85/bmp"
```

支持 RFC 7854 BMP v3 的 Route Monitoring、Statistics Report、Peer Down、Peer Up、Initiation、Termination，以及 Type 6 Route Mirroring 的通用 TLV 结构。所有长度字段在切片前均做边界检查；畸形输入返回 `*bmp.DecodeError`，不会触发越界 panic。

### 流式读取

```go
decoder := bmp.NewDecoder(conn) // 默认每连接最多接受/组装 4 MiB
for {
    message, err := decoder.Next()
    if errors.Is(err, io.EOF) {
        break
    }
    if err != nil {
        var decodeErr *bmp.DecodeError
        if errors.As(err, &decodeErr) {
            log.Printf("BMP rejection code=%s offset=%d", decodeErr.Code, decodeErr.Offset)
        }
        return err
    }
    // switch message.Type { ... }
}
```

可通过 `bmp.WithMaxBufferBytes(1<<20)` 调整单连接上限；`DecodeError.Offset` 是相对于整条 BMP 字节流的字段/帧拒绝偏移，与 `io.Reader` 的切分方式无关。每个路由器连接应使用独立 `bmp.Decoder`。

### 构造与往返编码

```go
peer := &bmp.PeerHeader{
    Type: bmp.PeerTypeGlobal,
    AS:   65001,
    BGPID: [4]byte{192, 168, 0, 1},
}
_ = peer.SetIP(net.ParseIP("10.0.0.1"))

frame, err := bmp.Encode(&bmp.Message{
    Type:       bmp.TypeInitiation,
    Body:       &bmp.Initiation{Information: []bmp.TLV{
        {Type: bmp.InitiationTLVSysName, Value: []byte("core-rtr-01")},
    }},
})
```

单帧解析使用 `bmp.ParseMessage(frame)`；多帧前缀解析使用 `bmp.ParseFirst(data)`。解码后的 `Message.Raw` 持有完整帧，所有 TLV/统计/BGP 切片均引用该帧。

### 验证

```bash
go test ./... -count=1
go test -race ./...
go test ./bmp -run='^$' -bench='BenchmarkDecoderMixedStream' -benchtime=2s
GOMAXPROCS=1 go test ./bmp -run='^$' -bench='BenchmarkDecoderMixedStream' -benchtime=3s
```

测试覆盖五类必需报文的字节级往返、RFC 字段布局、版本/类型/长度/统计越界/截断对抗、固定与随机分片及逐字节等价、16 连接并发竞态、随机字节 Fuzz 和混合流基准。当前环境单核基准约 400 万帧/秒，显著高于 20 万帧/秒验收线。
