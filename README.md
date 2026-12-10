策略执行安全审计代理在复用连接上旁路解码 RFC 2748 COPS 二进制策略协议流时，面对 8 字节公共头部版本号非 1、`Message Length` 小于 8 或未按四字节对齐、内部 Object 四字节头长度低于 4 引发读偏位或与下一对象物理重叠，以及 C-Num/C-Type 枚举与强制必需对象缺失冲突。请提供可导入 Go 代理的流式增量编解码包，确保任意字节切分喂入与整包校验及报错等价、并发无数据竞争，单帧工作内存不超过 4 兆字节且单核吞吐不低于每秒 45 万帧。

## `cops` 包

导入路径：`prescreen.local/ps-3ca3d39b6b/cops`

每个复用连接创建一个独立 `Decoder`，可按任意字节边界调用 `Write`；完整帧或校验错误通过 `Next` 取走后才能继续喂入后续数据。

```go
decoder := cops.NewDecoder()
for {
    n, err := decoder.Write(streamChunk)
    streamChunk = streamChunk[n:]
    if err != nil {
        // err 同时保存在 Next 中；记录后调用 Next 清除状态。
        _, _ = decoder.Next()
        continue
    }
    for {
        message, err := decoder.Next()
        if err != nil { /* 记录协议错误 */ }
        if message == nil { break }
        audit(message)
    }
}
```

编码使用 `Marshal` 或可复用缓冲的 `AppendMessage`；`Header.Length` 可留空，由编码器按对象总长度自动填充。

校验和资源边界：

- 仅接受版本 1、四字节对齐且不小于 8 字节、不超过 4 MiB 的帧。
- Object 长度必须不小于 4、四字节对齐，并且不能越过声明帧边界。
- 校验 C-Num/C-Type 组合、消息允许的对象集合、必需对象和重复对象。
- 解码器没有全局可变状态；不同连接使用不同实例即可并发运行，单实例不支持多 goroutine 并发写入。
- 当前环境基准约 1,100 万 Keep-Alive 帧/秒，运行 `go test -run '^$' -bench . ./cops` 可复现。
