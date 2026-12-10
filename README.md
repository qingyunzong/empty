企业园区网高可用监控服务在解析封装后的 HSRP v2 热备路由通告流时，现有解析器面对非法操作码与状态值、分组子项类型与声明长度冲突、虚拟地址族与载荷字节数不符以及跨包半帧输入时，出现主备状态误报与越界读取崩溃。

请为该高可用监控服务在当前仓库实现一个可导入的 Go 编解码包组件（供监控服务直接嵌入调用），处理 HSRP v2 流式编解码，满足以下验收目标：
1. 准确支持组状态、接口状态与文本/摘要认证子项的解码与往返编码，对非法版本与类型、分组号越界、子项长度不足或超出报文总长及截断输入稳定拒绝且无崩溃。
2. 连续字节流按整包、随机切分与逐字节输入所得通告帧序列和拒绝位置完全等价，多集群并发解码通过竞态检测。
3. 单解码器工作内存严格受限于可配置上界（默认不超过四兆字节），单核处理连续混合通告流时吞吐稳定达到每秒三十万帧以上，并提供涵盖边界校验、分片等价、并发与性能基准的测试。

## 组件：`hsrpv2` 流式编解码包

`hsrpv2` 包实现了封装后 HSRP v2 通告流的编解码，监控服务可直接导入：

```go
import "prescreen.local/ps-7f5d23aba6/hsrpv2"
```

流格式：每个 HSRP v2 报文前加 2 字节大端长度前缀。报文为 15 字节固定头
（版本/操作码/状态/地址族/分组号/标识符/优先级/定时器）+ 虚拟地址
（IPv4 4 字节，IPv6 16 字节）+ TLV 子项（组状态、接口状态、文本认证、
MD5 认证）。

```go
dec := hsrpv2.NewDecoder() // 默认单帧上限 2048、缓冲上限 4 MiB，均可配置
dec.Write(chunk)           // 任意切分的字节流；超限返回 ErrBufferFull
for {
    f, err := dec.Next()
    if f == nil && err == nil {
        break // 数据不足，等待更多输入
    }
    var fe *hsrpv2.FrameError
    if errors.As(err, &fe) {
        log.Printf("拒绝偏移 %d 的帧: %v", fe.Offset, fe) // 坏帧被跳过，流继续
        continue
    }
    handle(f) // f.State / f.Group / f.VirtualIP / f.TLVs ...
}
```

编码侧使用 `hsrpv2.NewEncoder(w).Encode(&frame)` 或
`hsrpv2.AppendStream(dst, &frame)`；单包级别使用 `hsrpv2.Marshal` /
`hsrpv2.Decode`。所有校验错误均包装包级哨兵错误（如
`ErrInvalidOpcode`、`ErrTLVLength`、`ErrTruncated`），可用 `errors.Is` 匹配。

测试与基准：

```sh
go test -race ./...                 # 边界校验、分片等价、并发
go test -run xxx -bench . ./hsrpv2/ # 性能基准（单核远超 30 万帧/秒）
```
