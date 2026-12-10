边界路由安全校验代理在同步 RPKI-to-Router（RFC 8210）缓存服务器的二进制流时，原有解析器遇到协议版本混用、固定类型 PDU 长度被篡改、IPv4/IPv6 前缀最大长度小于前缀长度或超出地址宽度、错误报告嵌套文本越界时，出现前缀表污染与解析崩溃。

请为该路由安全校验代理在当前仓库实现一个可导入的 Go 编解码包组件（供代理服务直接嵌入调用），处理 RPKI-RTR 流式编解码，满足以下验收目标：
1. 准确支持串口查询、缓存响应、IPv4/IPv6 前缀、结束数据、重置与错误报告等核心 PDU 的解码与往返编码，对非法版本与类型、固定尺寸不符、前缀掩码越界及嵌套错误报告长度溢出稳定拒绝且无恐慌。
2. 连续字节流按整块、随机分片与逐字节输入所得 PDU 序列和拒绝点完全等价，多会话并发解码通过竞态检查。
3. 单实例工作内存严格受限于可配置上界（默认不超过四兆字节），单核处理混合流时吞吐稳定达到每秒二十五万帧以上，并提供覆盖边界异常、分片等价、并发与性能的测试。

## rtr 包

实现位于 `rtr/`，导入路径 `prescreen.local/ps-635066ca4a/rtr`，严格按
RFC 8210 线格式实现版本 0 的流式编解码。

- `DecodeFrame` / `DecodeFrameN`：无状态单帧解码，作用于连续字节切片。
- `NewDecoder`：有界流式解码器，包装任意 `io.Reader`，容忍任意读边界；
  通过 `WithMaxPDU` 配置单 PDU/工作内存上界，默认 `DefaultMaxPDU`（4 MiB）。
- `NewEncoder` / `WritePDU` / `Encode`：PDU 序列化，与解码严格往返。
- 所有畸形输入返回 `*ProtocolError`（含流偏移 `Offset`），包装可经
  `errors.Is` 匹配的哨兵错误（`ErrBadVersion`、`ErrBadLength`、
  `ErrBadPrefix`、`ErrOverflow` 等），解码过程无恐慌。

### 快速上手

```go
dec, err := rtr.NewDecoder(conn, rtr.WithMaxPDU(1<<20))
if err != nil { /* 非法上界 */ }
for {
    pdu, err := dec.Next()
    if err == io.EOF { break }
    if err != nil {
        var pe *rtr.ProtocolError
        errors.As(err, &pe)
        log.Printf("reject at offset %d: %v", pe.Offset, pe)
        break
    }
    switch p := pdu.(type) {
    case *rtr.IPv4Prefix:
        // p.Flags / p.PrefixLen / p.MaxLen / p.Prefix / p.AutonomousSystem
    case *rtr.IPv6Prefix:
        // 同上，地址宽度 128
    case *rtr.EndOfData:
        // 会话同步完成
    }
}
```

### 测试与基准

- `go test ./...`：边界异常、前缀掩码越界、错误报告嵌套溢出、分片等价、
  截断、并发会话与内存上界。
- `go test -race ./...`：竞态检测。
- `go test -run='^$' -bench=. ./rtr`：混合流吞吐（输出 `frames/s`）。
