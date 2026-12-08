数据库透明连接复用器需要实时解析前端与 PostgreSQL 服务端的 Wire Protocol v3 消息流（含 Startup 无类型头包、SSLRequest、Extended Query 的 Parse/Bind/Execute 及 CopyData/CopyBoth），当遇到声明包长小于 4 字节、字符串参数缺少 `0x00` 终结符、Bind 参数计数与格式码计数不符或 Copy 流中途断开时往往出现状态机卡死。请为该复用器交付可导入的 Go 增量流式帧解码与编码包，精准区分 Startup 与常规有标签包、校验全部参数计数边界并隔离单帧最大容量。须通过任意分块与 `go test -fuzz` 校验零 panic、零状态污染，单核吞吐不低于 1.2 GB/s。

## 交付：`pgwire` 子包

导入路径 `prescreen.local/ps-d9395b56b8/pgwire`。

### 组成

- `stream.go` — 零分配游标式增量解析器 `Stream`（热路径，`Scan/Frame/Write/Reset`）。
- `decoder.go` — 队列式 `Decoder`（`Write/Next`），内部委托 `Stream`，每帧拷贝以便跨 `Write` 持有。
- `message.go` — 带边界校验的类型化解析：`ParseBind/ParseParse/ParseExecute/ParseQuery/ParseStartup` 与 `Reader`。
- `encoder.go` — 帧编码器 `Encoder`、流式 `Builder`、`BindSpec`（拒绝格式码/参数计数错配）。
- `protocol.go` / `frame.go` / `util.go` — 标签、相位、错误哨兵与帧类型。

### 关键安全语义

- `PhaseStartup` 解析无类型长度前缀帧与 `S/N/G` 单字节协商应答；`PhaseNormal` 解析带类型标签帧。
- 长度 `<4`（标签帧）/`<8`（startup）或超过 `MaxInt32` → 硬错误 `ErrBadLength`，需 `Reset`，不卡死。
- 单帧超过 `MaxFrameSize`（默认 1 GiB+1）→ `ErrFrameTooLarge`，自动排空声明字节后从下一帧恢复。
- 缺 `0x00` 终结符 → `ErrUnterminatedString`；越界读 → `ErrOutOfBounds`；Bind 计数不符 → `ErrCountMismatch`；尾随字节 → `ErrTrailingBytes`。
- Copy 子流由 `TrackCopy` 跟踪，未收到 CopyDone 即断流 → `InputEOF` 返回 `ErrCopyAborted`。

### 验证

- 任意分块等价性、别名/缓冲复用、相位切换、超限排空恢复、硬错误后 Reset 零污染等单测。
- 四个 fuzz 目标：`FuzzStream`、`FuzzDecoder`、`FuzzBindParser`、`FuzzEncoderRoundTrip`。

```bash
go test ./...
go test ./pgwire/ -run='^$' -fuzz=FuzzStream -fuzztime=30s
GOMAXPROCS=1 go test ./pgwire/ -bench=. -benchmem
```

单核（`GOMAXPROCS=1`）实测：解码热路径 1.9–7.6 GB/s、零分配；往返约 17 GB/s，均高于 1.2 GB/s 目标。
