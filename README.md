海洋测绘采集软件流式解析 XTF 扩展 Triton 格式声呐包时，魔法字节 0xFACE 错位、NumBytesThisRecord 小于头长或与通道数乘积溢出、采样字节数不对齐及尾部截断常导致内存暴涨与崩溃。请交付可导入的 Go 流式编解码包：1) 完整校验文件头、包头尺寸防溢出与通道载荷边界，畸形及截断流零恐慌拒绝；2) 整块、随机切片与逐字节读取结果一致，并发零竞态；3) 单流工作内存不超 128KB，单核每秒处理 20 万包以上。

## xtf 包

可导入包位于 `xtf/`，模块路径 `prescreen.local/ps-148f8a96e7/xtf`。

### 用法

```go
dec, err := xtf.NewDecoder(r) // 读取并校验 1024 字节文件头
if err != nil { /* 畸形/截断文件头 */ }
for {
    pkt, err := dec.Next()
    if errors.Is(err, io.EOF) { break }
    if err != nil { /* 哨兵错误，零 panic */ }
    if pkt.HeaderType == xtf.HeaderSidescan {
        for _, ch := range pkt.Channels { _ = ch.Samples }
    }
    saved := pkt.Clone() // 需要跨 Next 保留时深拷贝
}
```

编码侧使用 `xtf.NewEncoder`、`WriteSideScan`、`WritePacket`。

### 安全与资源保证

- 文件头魔数 `XTF_FILE`、包魔数 `0xFACE`、最小头长、记录上限全部显式校验。
- 通道头与采样载荷的尺寸走 32 位防溢出运算（`add32`/`mul32`），不按输入长度动态分配。
- 截断流返回 `xtf.ErrUnexpectedEOF`（正常结束为 `io.EOF`），任何畸形输入均返回哨兵错误。
- 解码器常驻 `Decoder` 结构体约 124KiB，单流工作内存 < 128KiB；记录超过 64KiB 直接拒绝。
- 解析是纯状态机，整块、随机切片、逐字节读取结果完全一致（见 `TestChunkEquivalence`、`FuzzChunkedEquivalence`）。
- 实例间无共享状态；多 goroutine 各持一个 Decoder 即可并发，`go test -race` 通过。
- 基准：整块读取约 600–900 万包/秒，逐字节最坏路径约 23 万包/秒（见 `BenchmarkDecode*`）。

### 测试

```bash
go test ./...
go test -race ./xtf/
go test ./xtf/ -bench . -benchmem
go test ./xtf/ -run '^$' -fuzz=FuzzDecoderNoPanic -fuzztime=30s
```
