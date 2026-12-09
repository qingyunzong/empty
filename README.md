远程桌面审计代理在分片流上解析 RFB（VNC）服务端帧缓冲更新（Raw、CopyRect、RRE、Hextile、ZRLE）报文时，矩形坐标与宽高相加溢出当前视口或 16 位整型、ZRLE/RRE 子流尺寸超出载体及 SetColourMapEntries 溢出常导致内存崩溃。请构建可导入 Go 审计代理的 RFB 流式增量编解码校验包，确保逐字节切分等价、内存严格封顶并在竞态扫描下零异常。

## `rfb` 包

可导入路径：`prescreen.local/ps-5e4f72e850/rfb`

面向审计代理的 RFB（RFC 6143）服务端消息流式校验器，覆盖
`FramebufferUpdate` 的 Raw / CopyRect / RRE / Hextile / ZRLE 五种编码以及
`SetColourMapEntries`。

### 核心保证

- 逐字节切分等价：`Decoder` 是可恢复状态机，任意分片（含一次一个字节）产出
  的事件序列与整包喂入完全一致，测试对每条报文枚举多种切分并做事件级比对。
- 整型与视口安全：`x+width`、`y+height` 一律在 32/64 位算术中计算，先查
  16 位线框范围再查配置视口；所有乘法经 `mulChecked` 防回绕，载荷尺寸在缓冲
  任何字节之前封顶。
- 内存硬上限：留存线框字节永不超过 `Config.MaxBuffered`（含后备数组精确分配），
  RRE/ZRLE 载体受独立上限约束，ZRLE 解压受 `Config.MaxDecompressed` 限制，
  调色板/子矩形/颜色表条目均有计数上限。
- ZRLE 严格性：zlib 成员做 CMF/FLG 与 Adler-32 边界校验，拒绝尾随字节与第二
  成员；瓦片流逐游标遍历，校验调色板索引位宽、子矩形几何与瓦片边界，不按像素
  分配内存。
- 零异常：畸形输入只返回包装了哨兵错误（`ErrMalformed`、`ErrGeometryOverflow`、
  `ErrLimitExceeded` 等，可用 `errors.Is` 判断）的错误并毒化解码器；fuzz 与
  `-race` 下无 panic、无数据竞争。`Decoder` 内部互斥，可被多 goroutine 共享。

### 快速使用

```go
cfg := rfb.DefaultConfig()
cfg.ViewportW, cfg.ViewportH = 1920, 1080

dec, err := rfb.NewDecoder(cfg)
if err != nil { /* 配置非法 */ }

for chunk := range networkReader.Chunks() { // 任意大小，含 1 字节
    events, err := dec.Feed(chunk)
    if err != nil { // 硬错误，dec 已毒化，需 dec.Reset()
        break
    }
    for _, ev := range events {
        switch e := ev.(type) {
        case *rfb.RectEvent:               // 已通过全部几何/子流校验
        case *rfb.FramebufferUpdateEvent:  // 一条更新的边界事件
        case *rfb.ColourMapEvent:
        }
    }
}
if err := dec.End(); err != nil { /* 流在消息中间结束 */ }
```

`Encoder` 产出经过同一套校验规则的合规报文，便于审计代理回注或做往返验证；
`Parse` 是一次性整包解析的便捷封装。

### 验证

- `go test ./...`：往返、切分等价、畸形拒绝、上限触发、载荷捕获等用例。
- `go test -race ./...`：共享解码器/编码器并发扫描。
- `go test -fuzz=FuzzDecoder -fuzztime=30s ./...`：随机输入下无 panic、无
  切分分歧、无超上限留存。
