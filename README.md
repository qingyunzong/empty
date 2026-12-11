空域监视接收站解码封装在二进制捕获流中的 ADS-B Mode-S 56 位与 112 位电文时，DF 下行格式码与实际比特长度冲突、24 位 CRC 多项式余数非零、CPR 奇偶位置帧时间窗倒置及截断帧常导致航迹错乱或解包崩溃。请交付可导入的 Go 流式编解码包：1) 准确编解码短长电文、校验 24 位多项式并拦截长度与类型冲突，畸形输入零恐慌报错；2) 整块、随机切片与逐字节喂入输出完全一致，并发零竞态；3) 单解码器内存不超 64KB，单核每秒处理 45 万电文以上。

## Go 包

规范实现位于 `adsb` 子包，导入路径：

```go
import "prescreen.local/ps-6cb019c03b/adsb"
```

模块根路径也提供同名 `adsb` 便捷别名：

```go
import adsb "prescreen.local/ps-6cb019c03b"
```

`adsb.StreamDecoder` 解析连续拼接的 56/112 位 Mode-S 帧：DF 0..15 对应 7 字节短帧，DF 16..31 对应 14 字节长帧。若二进制捕获文件另有记录头或长度前缀，应先剥离捕获封装，再把 Mode-S 载荷喂给解码器。

## 快速使用

```go
frame, err := adsb.DecodeHex("8D4840D6202CC371C32CE0576098")
if err != nil {
    // CRC、长度或 DF 冲突均返回可 errors.Is 判断的 *adsb.Error。
    log.Fatal(err)
}
address, _ := frame.ICAO24() // 0x4840D6

body, _ := hex.DecodeString("8D4840D6202CC371C32CE0") // CRC 前的 11 字节
encoded, err := adsb.EncodeFrame(17, body)
_ = encoded // 自动追加 CRC-24，结果与上述样本一致
```

流式喂入任意分片：

```go
decoder := adsb.NewStreamDecoder()
for _, chunk := range chunks {
    for _, result := range decoder.Feed(chunk) {
        if result.Err != nil {
            // result.Frame 可能仍包含可诊断字段；坏 CRC 不会中断后续帧。
            log.Printf("frame offset=%d error=%v", result.Start, result.Err)
            continue
        }
        _ = result.Frame
    }
}
for _, result := range decoder.Finish() {
    // 流尾不足 7/14 字节时返回 ErrTruncated。
    log.Print(result.Err)
}
```

同一逻辑字节流无论整块 `Feed`、随机切片还是逐字节 `FeedByte`，快照结果（偏移、DF、原始字节、CRC 诊断和错误类型）完全一致。`StreamDecoder` 只保留不足一帧的前缀，实测结构体大小为 40 字节。

## ADS-B / CPR

- `DecodeIdentification` 解码 DF17/18 TC 1..4 的 8 字符呼号和 emitter category，公开样本解出 `KLM1023`。
- `ParseAirbornePosition` 解析 TC 9..18 的 Q 位高度、T/F 标志和 17+17 位 CPR 坐标。
- `DecodeCPRPair` 实现 even/odd 全局配对、`j/m/NL` 解析和经度归一化；公开向量 `8D40621D58C382D690C8AC2863A7` + `8D40621D58C386435CC412692AD6` 得到约 `52.257202, 3.919373`。
- `PairPosition` / `CPRWindow` 执行机载 10 秒奇偶帧时间窗校验，并按时间戳选择较新坐标；时间戳与奇偶顺序倒置时标记 `Reordered`，不会误判或崩溃。

## 验证

```sh
go test ./...
go test -race ./...
go vet ./...
GOMAXPROCS=1 go test ./adsb -run '^$' -bench 'BenchmarkStreamDecoder' -benchtime=1s
```

在本机 Go 1.27、`GOMAXPROCS=1`、共享容器存在约 4.8 负载时，`-count=3` 的保守结果约为：逐字节 `FeedByte` 0.52–0.67 µs/帧（约 150–190 万帧/秒），每次 `Feed` 一帧 0.16–0.23 µs/帧（约 430–620 万帧/秒），1024 帧整块 `Feed` 0.18–0.27 ms/块（约 380–570 万帧/秒），均高于 45 万帧/秒要求。空闲环境下数值更好；性能数字随 CPU 和调度变化，应以目标环境基准为准。
