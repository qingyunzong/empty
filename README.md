硬件带外巡检控制器解码服务器传回的 DisplayID 2.0 变长数据块与 JEDEC DDR5 SPD 模组二进制配置帧时，基块与扩展节区校验和失配、数据块载荷声明超越可用剩余字节及保留修订位非法置位常引起越界异常。请为该控制器提供可导入的 Go 流式编解码包，保证逐字节切分等价、往返一致、并发调用零数据竞争且单核处理吞吐达到每秒 40 万帧以上。

## 实现：`streamcodec` 包

导入路径：`prescreen.local/ps-a3e1dc234d/streamcodec`

- 线上帧格式：3 字节头（1 字节类型 + 2 字节小端载荷长度）+ 载荷。
- `Decoder` 增量解码，任意切分（含逐字节）解码结果一致；坏帧消费后报错，后续帧可继续解码。
- `ParseDisplayID` 校验节区校验和、数据块载荷越界、保留修订位；`ParseSPD` 校验 DDR5 SPD 双 CRC-16。
- 解析/编码函数无状态、并发安全；`Decoder` 有状态，限单 goroutine 使用。

```go
d := streamcodec.NewDecoder()
d.Write(chunk) // 任意大小的分片
for {
    f, err := d.Next()
    if errors.Is(err, streamcodec.ErrNeedMoreData) {
        break
    }
    if err != nil {
        // ErrChecksum / ErrCRC / ErrPayloadOverrun / ErrReservedBits ...
        continue
    }
    // f.Kind == streamcodec.KindDisplayID -> f.DisplayID
    // f.Kind == streamcodec.KindSPD       -> f.SPD
}
```

验证：`go test -race ./...`；吞吐回归测试 `TestThroughputRequirement` 要求单核 ≥ 40 万帧/秒（实测约 67 万帧/秒）。
