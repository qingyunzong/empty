交易前置机在流式切分连续到达的定界二进制-文本混合金融报文（FIX 4.4 协议）时，遇到 `8=FIX` 起始标签缺失、标签 `9` 声明正文字节长度与 `10=` 校验标签位置矛盾、二进制定界域 `95/96` 内部恰好含 `0x01` 分隔符导致误拆包以及校验和模 256 失配等问题。请为该前置机实现可导入的 Go 流式增量消息重组与严格编解码包，确保任意字节切分喂入完全等价且在并发竞态测试下零恐慌，单核每秒处理 40 万条消息以上。

## 实现入口

可导入包位于 `fix44/`，导入路径为 `prescreen.local/ps-e60d364dfe/fix44`。
核心入口：

- `fix44.NewStreamDecoder` / `StreamDecoder.Feed` / `StreamDecoder.Next`：任意字节切分的增量重组、错误返回与自动重同步。
- `fix44.Decode` / `fix44.Encode`：严格 FIX 4.4 帧编解码、模 256 校验和、`95/96` 长度定界二进制解析。
- `fix44.NewReader`：直接包装 `io.Reader` 的逐消息读取器。

验证命令：

```sh
go test ./... -count=1
go test -race ./... -count=1
GOMAXPROCS=1 go test ./fix44 -run='^$' -bench=BenchmarkStreamFeedAndNext -benchtime=400000x
```

测试覆盖任意切点/随机分片等价、`96` 内含 `0x01`、缺失 `8` 的严格/宽容模式、`9` 与 `10` 位置矛盾恢复、校验和失配恢复、并发写入/读取和模糊输入。
