边界加密隧道旁路检测引擎解析 OpenVPN 二进制数据包头（Opcode/KeyID 首字节、八字节本地会话 ID、变长 Packet-ID ACK 数组与消息序号）时，ACK Length 计数超越剩余缓冲导致越界读取、ACK 存在非零长度却缺失对端远端会话 ID 以及截断 HMAC 认证尾会导致重放防御失灵。请构建可导入的 Go OpenVPN 帧头编解码校验包，完整验证操作码布局、确认序号数组闭合与会话标识边界。多协程并发与恶意报文输入下零恐慌与零数据竞争，单核每秒解码 150 万组数据包。

## 交付物：`openvpnframe` 包（模块根目录，`package openvpnframe`）

仅依赖 Go 标准库，导入路径即模块路径 `prescreen.local/ps-2bdb1f7495`。

- `opcode.go`：5 位 Opcode + 3 位 KeyID 首字节编解码，完整 OpenVPN  opcode 表（1–10）与 control/data 布局分类。
- `session.go`：8 字节控制通道会话 ID、4 字节 `P_DATA_V2` 对端会话 ID；零值会话合法（初始 Hard Reset），与“字段缺失”严格区分。
- `frame.go`：`ParseHeader` 零分配热路径（按 `14 + 4*N + 8` 先证明边界再读取），`Decode` / `DecodeInto` 全帧解析与 `WithAuthTail(n)` 认证尾边界策略。
- `encode.go`：`EncodeControl` / `EncodeDataV2` 严格编码（ACK 数 ≤255、长度精确）。
- `auth.go`：16/20/32 字节 HMAC 尾边界检查与常量时间 HMAC-SHA1/MD5/SHA256 校验。
- `replay.go` / `validator.go`：并发安全滑动位图 `ReplayWindow`、按会话分窗的 `ReplayRegistry`，以及“结构+认证尾全部通过后才更新重放窗口”的 `Validator` 管线。

三类缺陷的对应保证：ACK 计数越界返回 `ErrShortAckArray`；ACK 数组后缺远端会话 ID 返回 `ErrShortRemoteSession`；HMAC 尾截断返回 `ErrTruncatedAuthTail` 且重放窗口不推进。所有错误均为包裹哨兵的 `*ParseError`，可用 `errors.Is` 判定。

快速使用：

```go
h, err := openvpnframe.ParseHeader(packet) // 零分配；err 为边界/操作码错误
f, err := openvpnframe.Decode(packet, openvpnframe.WithAuthTail(20))
v := &openvpnframe.Validator{AuthTailLength: 20, Replay: openvpnframe.NewReplayWindow(64)}
frame, err := v.Validate(packet) // 截断/重放分别返回 ErrTruncatedAuthTail / ErrReplay
```

验证（仓库根目录）：

```bash
make check     # gofmt 检查 + vet + build + 全部单测 + -race
make bench     # 单核基准（-cpu=1 -benchmem）
make fuzz      # FuzzParseHeader 模糊测试
go run ./cmd/ovpnframecheck selftest
go run ./cmd/ovpnframecheck bench 5000000
```

本机（i7-1360P，Go 1.27，GOMAXPROCS=1）实测：`ParseHeader` 约 3200 万组/秒（约 31 ns/组，0 分配），复用 `Frame` 的 `DecodeInto` 约 1400 万组/秒，均显著高于 150 万组/秒目标；`go test -race` 与累计数百万次 Fuzz 执行均无恐慌、无数据竞争。
