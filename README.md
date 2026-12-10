智能产线控制器代理在转发 Beckhoff ADS/AMS over TCP 流量时，原有解析器遇到保留头字段非零、外层 AMS TCP 长度与内嵌 ADS 数据区长度冲突、超大读写长度声明或半包粘连时，频发巨额内存预分配、切片越界恐慌以及路由目标网络地址错乱。

请为该产线控制器代理在当前仓库用 Go 实现一个可直接导入调用的 ADS/AMS TCP 流式编解码包，满足以下验收目标：
1. 准确支持设备信息、读写、状态控制与批量读写通知帧的解码与往返编码，对非零保留位、外层与内层长度不匹配、超限载荷声明、截断网络标识及非法状态标志稳定拒绝且不崩溃。
2. 连续字节流按整包、随机分片与逐字节喂入所得消息序列和错误位置完全等价，多连接并发解码通过竞态检测。
3. 单连接缓存严格受限于可配置上限（默认不超过四兆字节），单核解析连续混合工控流时吞吐稳定达到每秒二十万帧以上，并提供涵盖边界异常、分片等价、并发与单核性能的测试。

## 实现

包 `ads`（导入路径 `prescreen.local/ps-e802f99ed7/ads`）提供面向连接的
Beckhoff AMS/TCP（TCP 48898）流式编解码，纯标准库、无第三方依赖。

- `Frame` / `Payload`：强类型帧与九类 ADS 命令载荷（设备信息、读、写、
  读状态、写控制、注册/删除通知、批量通知、读写）。
- `NewDecoder(r)` / `(*Decoder).Next()`：透明处理半包与粘包，错误携带
  `DecodeError.Offset`（出错帧在连接流中的字节起点），出错后解码器自锁。
- `NewEncoder(w)` / `(*Encoder).WriteFrame(f)`：单次 `Write` 输出整帧，
  内部加锁可被多 goroutine 共用。
- `WithMaxPayload(n)`：配置单连接缓存与声明长度上限，默认
  `DefaultMaxPayload = 4 MiB`；超长声明在读入前即被拒绝，杜绝巨额预分配。
- 所有切片访问经边界检查游标，畸形输入返回 `ErrReserved`、
  `ErrLengthMismatch`、`ErrTooLarge`、`ErrTruncated`、`ErrFlags` 等
  哨兵错误（支持 `errors.Is`），不会 panic。

### 快速上手

```go
dec := ads.NewDecoder(conn)                 // 可用 ads.WithMaxPayload(1<<20) 调整上限
for {
    frame, err := dec.Next()
    if errors.Is(err, io.EOF) { break }
    if err != nil { /* DecodeError 带 Offset，关闭连接即可 */ }
    // frame.Payload 按类型断言处理
}

enc := ads.NewEncoder(conn)
_ = enc.WriteFrame(&ads.Frame{
    TCPCommand: ads.CmdAMSCommand,
    Target:     ads.Addr{NetID: ads.MustParseNetID("192.168.0.20.1.1"), Port: 851},
    Source:     ads.Addr{NetID: ads.MustParseNetID("10.0.0.5.1.1"), Port: 32905},
    InvokeID:   1,
    Payload:    &ads.ReadRequest{IndexGroup: 0xF020, IndexOffset: 0x1234, Length: 128},
})
```

### 测试与基准

- `go test ./ads/`：往返编码、保留位/长度冲突/超限/截断/非法标志拒绝、
  分片等价（整包、随机分片、逐字节）、半包粘包、并发解码/编码。
- `go test ./ads/ -race`：竞态检测。
- `go test ./ads/ -run='^$' -bench=.`：单核混合流解码基准（实测约
  每秒千万帧量级，远超 20 万帧/秒门槛）。
- `go test ./ads/ -run='^$' -fuzz=FuzzUnmarshalFrame`：随机字节 fuzz，
  验证任意输入不 panic 且可解码帧往返稳定。
