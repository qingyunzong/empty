# SOFABolt v1/v2 Go 流式编解码包

`boltcodec` 是零外部依赖的可导入 Go 包，用于在 TCP 字节流上解码和编码
SOFABolt v1/v2 RPC 帧，仅使用 Go 标准库。

## 能力

- 支持 v1/v2、请求/响应的定长头差异与变长三段载荷。
- 状态化 `Decoder` 接受任意字节分片，半包不产生帧，跨 `Write` 自动续拼。
- 完整校验类名、扩展头、正文长度之和，并在读取载荷前拒绝超过上限的帧。
- 支持 v2 可选 CRC32 尾字段；缺失保持半包，篡改返回 `ErrChecksum`。
- 畸形帧使解码器进入终态，避免错误推进读取位置导致整条流失同步。
- 默认帧上限 1 MiB，硬上限 4 MiB；解码缓冲和载荷复制峰值低于 16 MiB。
- 提供 `MarshalFrame`、`AppendFrame`、`FrameEncoder`、`Decoder`、`FrameReader`。

## 流式解码

```go
decoder, err := boltcodec.NewDecoder()
if err != nil {
    return err
}

for {
    n, err := conn.Read(buffer)
    if n > 0 {
        if _, err := decoder.Write(buffer[:n]); err != nil {
            return err
        }
    }
    if errors.Is(err, io.EOF) {
        _ = decoder.Close()
        break
    }
    if err != nil {
        return err
    }
}

for {
    frame, err := decoder.Next()
    if err != nil {
        if errors.Is(err, io.EOF) {
            break
        }
        return err
    }
    handle(frame)
}
```

也可以直接包装 `io.Reader`：

```go
reader, err := boltcodec.NewFrameReader(conn)
for {
    frame, err := reader.Next()
    if errors.Is(err, io.EOF) {
        break
    }
    if err != nil {
        return err
    }
    handle(frame)
}
```

## 编码与校验和

```go
frame := &boltcodec.Frame{
    Version:     boltcodec.ProtocolV2,
    Type:        boltcodec.TypeRequest,
    CommandCode: boltcodec.CommandRPCRequest,
    RequestID:   1001,
    Timeout:     3000,
    HasCRC:      true,
    ClassName:   []byte("com.example.AccountService"),
    Header:      []byte("extension-header"),
    Content:     []byte("request-body"),
}

data, err := boltcodec.MarshalFrame(frame)
```

连续编码多个帧时优先使用 `AppendFrame` 复用目标数组；CRC32 只计算当前追加帧，
不会把目标数组中已有帧纳入校验范围。

## 验证

```sh
go test ./...
go test -race ./...
go vet ./...
GOMAXPROCS=1 go test ./boltcodec -run '^$' -bench . -benchmem -count=3
```

当前环境的单核小帧解码基准约为 556 万至 773 万帧/秒，高于 55 万帧/秒目标。
