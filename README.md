电网广域监测中心在并发接收海量 PMU 上报的 IEEE C37.118.2 同步相量流时，现有解析组件面对损坏同步字、声明帧长小于最小头尾尺寸、多站配置通道数虚高、CRC-CCITT 校验失败以及跨包半帧粘连时，频发切片越界恐慌、大内存预分配和相量通道错位。

请为该广域监测中心在当前仓库实现一个可导入的 Go 编解码包组件（供监测服务直接嵌入调用），处理 IEEE C37.118.2 流式编解码，满足以下验收目标：
1. 完整支持数据帧、头帧、配置帧与命令帧的解码与往返编码，对非法同步字与版本号、帧长越界、通道声明与实际载荷冲突、CRC 校验失败及截断输入稳定拒绝且零恐慌。
2. 同一连续字节流按整块输入、随机分片与逐字节输入所得帧序列和拒绝偏移完全等价，多 PMU 连接并发解码通过竞态检测。
3. 单连接解码器工作内存严格受限于可配置上限（默认不超过四兆字节），单核解析连续混合相量流时吞吐稳定达到每秒二十万帧以上，并提供覆盖畸形对抗、分片等价、并发与性能基准的测试。

## 实现：`c37118` 包

`c37118`（导入路径 `prescreen.local/ps-e76d440f2c/c37118`）提供
IEEE C37.118.2 同步相量流的流式编解码：

- 支持数据帧、头帧、配置帧 1/2、命令帧（含扩展命令）的解码与字节级
  往返编码；配置帧 3 识别后按不支持稳定拒绝。
- `Decoder` 按连接使用：同步字重同步、版本校验、FRAMESIZE 上下界、
  CRC-CCITT 校验、通道声明与载荷一致性校验，所有拒绝以携带绝对流
  偏移的 `*RejectError` 上报，且拒绝序列与输入分片方式无关。
- 工作内存严格受限：`WithMaxBufferBytes`（默认 4 MiB）限制缓冲，
  `WithMaxFrameSize` 限制单帧；通道数先校验后分配，杜绝大内存预分配。
- 解码到配置帧后自动用于后续数据帧解析，也可用 `WithConfig` 预设。

```go
d := c37118.NewDecoder()
for chunk := range chunks {
    if _, err := d.Write(chunk); err != nil { /* ErrBufferFull: 先排空 */ }
    for {
        f, err := d.Next()
        if err == c37118.ErrNeedMoreData {
            break
        }
        if rej, ok := err.(*c37118.RejectError); ok {
            log.Printf("reject %d bytes @%d: %s", rej.Length, rej.Offset, rej.Reason)
            continue
        }
        handle(f) // *DataFrame / *ConfigFrame / *HeaderFrame / *CommandFrame
    }
}
```

测试覆盖畸形对抗、分片等价、并发（`-race`）、内存上限与吞吐基准：

```sh
go test -race ./...
go test -bench=. -run=^$ ./c37118/
go test -fuzz=FuzzDecoder -fuzztime=30s -run=^$ ./c37118/
```
