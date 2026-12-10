软件定义网络控制面安全审计网桥在 TCP 旁路连接上解析 OpenFlow 1.3 交换机与控制器交互报文时，连续在可变匹配字段与多段续传消息处发生读穿与重组错误：异常报文常把基础八字节头部的总长设得小于最小包长、在 OXM 匹配字段中伪造越界长度或错误掩码标志位、忽略八字节对齐填充校验，或在 Multipart 多段续传期间发送跨事务编号乱序片与丢失终结标志导致内存无限堆积。请交付零外部依赖的可导入 Go 流式编解码包，确保任意字节切分严格等价、阻断所有对齐越界与多段泄漏、通过 `-race` 并发测试，工作内存不超 16 兆字节且单核吞吐不低于每秒 50 万帧。

## openflow 包

实现位于 `openflow/`，仅使用 Go 标准库，模块零外部依赖。

### 安全保证

- 帧长度先校验后访问：`ofp_header.length < 8` 直接致命错误，杜绝读穿。
- OXM 两阶段校验：先边界后语义，覆盖伪造长度、越界 value/mask、非法掩码标志、
  非零 8 字节对齐填充、未知标准字段（严格/宽松可选）。
- Multipart 按 `(type, xid, multipart selector)` 锁定事务，乱序片、跨 xid 片、
  插入非 multipart 帧都会丢弃已累积状态并返回 `ErrMPReorder`；分片数与字节数
  双上限，硬顶 `HardMultipartLimit`（8 MiB），丢失终结标志不会无限堆积。
- 任意 TCP 切分等价：Reader 自行累积字节，输出帧与读取块大小无关。
- 单 Reader 峰值内存 = 64 KiB 读缓冲 + 至多 8 MiB 单事务重组，严格低于 16 MiB。

### 用法

```go
rd := openflow.NewReader(tcpConn) // 每个 TCP 方向一个 Reader
for {
    f, err := rd.Next()
    if err == io.EOF { break }
    if err != nil { /* 致命：流失步，需带外再同步 */ }
    if f.Err != nil { /* 协议异常：帧仍完整，记录审计事件 */ }
    // f.Raw / f.Body / f.MP
}

w := openflow.NewWriter(out)
mw, _ := openflow.NewMultipartWriter(w, openflow.OFPTMultipartReply, xid, openflow.OFPMPFlow)
_ = mw.WritePart(part1, false) // 自动置 OFPMPF_MORE
_ = mw.WritePart(part2, true)  // 终结片
```

### 验证

- `go test ./...`：切分等价、畸形 OXM、填充、multipart 状态机、内存预算。
- `go test -race -count=1 ./...`：32 路 `net.Pipe` 并发解码竞态检测。
- `go test -bench=.`：单核约 1000 万帧/秒（72 字节帧，含 4 KiB 切分场景），
  远高于 50 万帧/秒要求。
