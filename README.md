边缘物联网网关解包 RFC 8323 CoAP-over-TCP 变长帧时，首字节四比特 Len Nibble 十三/十四/十五扩展无符号长度相加溢出、四比特 TKL 超过八字节上限以及后续 Option 十三/十四 Delta-Length 双扩展编码遇到零xFF 载荷标界越界极易引发缓冲区越界。请提供可导入 Go 物联网代理的 CoAP-TCP 编解码校验实现，严格核对空零载荷但存在 Payload Marker、BERT Block 块尺度合法值及往返规范序列化。任意字节流切分与多协程并发场景下确保稳定拒收越界帧。

## coaptcp 包

`coaptcp`（模块路径 `prescreen.local/ps-fb6f290f79`，包目录为仓库根）是面向
不可信 TCP/TLS 链路的 RFC 8323 CoAP-over-TCP 防御式编解码实现。

- `FrameReader` / `SplitFrame`：从任意切分的字节流定界变长帧，Len Nibble
  13/14/15 扩展全程使用有界无符号运算并对照可配置上限，TKL 大于 8 在读 body
  前即拒收；保留值 nibble 15 返回 `ErrLengthOverflow`。
- `ParseMessage`：逐字节游标解码 Code、Token、Option 的 13/14 Delta/Length
  双扩展与 0xFF Payload Marker，所有读取均做边界检查；空载荷携带 Marker、
  保留 nibble 15、选项号 0、非升序选项和截断输入全部返回哨兵错误而非 panic。
- `Marshal` / `FrameWriter`：选项排序后采用最小扩展编码，确定性规范序列化并
  支持 `Marshal -> Parse -> Marshal` 字节级往返。
- BERT（`block.go`）：按 RFC 8323 §2.2.4 强制块尺度为 1024/2048（区间
  [1024,2048] 内的 2 的幂）、3 字节选项、16 位 NUM 对齐以及 More=1 时载荷为
  块尺度正整数倍。

解析入口为纯函数，无共享可变状态，可被多协程并发调用；每个连接使用独立
`FrameReader`。运行 `go test -race ./...` 与 `go test -fuzz` 覆盖随机字节流。

```go
reader := coaptcp.NewFrameReader(conn, coaptcp.DefaultMaxFrameSize)
msg, frame, err := reader.ReadMessage() // 越界/畸形帧返回哨兵错误
wire, err := coaptcp.Marshal(msg)       // 规范序列化，可直接回写
```
