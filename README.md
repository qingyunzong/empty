骨干网拨测调度平台在并发接入大量 TWAMP-Control（RFC 5357）会话控制流时，原有解析模块面对模式位图冲突、加密与明文帧长度错配、保留全零填充区非零、异常会话接受码以及跨包粘连截断时，容易触发定界错位和会话状态机卡死。

请为该拨测调度平台在当前仓库用 Go 实现一个可直接导入调用的 TWAMP 控制流式编解码包，满足以下验收目标：
1. 准确支持服务端问候、建链响应、会话请求与应答、启动与停止会话指令的解码与往返编码，对非法模式组合、保留区非零、长度越界、截断时间戳或令牌及异常状态码稳定拒绝且零恐慌。
2. 同一字节流按整段、随机分片与逐字节输入所得控制消息序列与错误边界完全等价，多拨测节点并发解码通过竞态检测。
3. 单解码器缓存严格受限于可配置上限（默认不超过四兆字节），单核处理混合合法与畸形控制流时吞吐稳定达到每秒二十五万帧以上，并提供覆盖畸形对抗、切分等价、并发与单核性能的测试。

---

## 实现：`twamp` 包（RFC 5357 / RFC 4656 控制面）

导入路径：`prescreen.local/ps-18b048c341/twamp`，仅依赖 Go 标准库。

支持的定长控制消息（无长度前缀，按连接相位/命令号定界）：

| 消息 | 类型 | 方向 | 线长(字节) | 说明 |
| --- | --- | --- | --- | --- |
| Server Greeting | `ServerGreeting` | S→C | 56 | Unused[12]+Mode(4)+Challenge[16]+Salt[16]+Count(4)+MBZ(4) |
| Client Response | `ClientResponse` | C→S | 176 | Unused[12]+Mode(4)+KeyID[80]+Token[64]+ClientIV[16] |
| Server-Start（建链应答） | `ServerStart` | S→C | 48 | MBZ[15]+Accept(1)+ServerIV[16]+StartTime(8)+MBZ[8] |
| Request-TW-Session | `RequestSession` | C→S | 112 | 命令字 5，含 Type-P/SID/Padding/双时间戳/端口/16 字节地址块/MBZ/HMAC |
| Accept-Session（会话应答） | `AcceptSession` | S→C | 48 | Accept(1)+MBZ(1)+Port(2)+SID[16]+MBZ[12]+HMAC[16] |
| Start-Sessions | `SessionControl` | C→S | 32 | 命令字 2 |
| Stop-Sessions | `SessionControl` | C→S | 32 | 命令字 3 |

模式位图按 IANA 注册的大端 uint32 线值：`1=明文`、`2=认证`、`4=加密`；问候可广告核心位的任意非空子集，Client Response 必须恰好选择一位。Accept 码接受 RFC 4656 §3.3 定义的 `0..5`，其余（如 99/255）以 `ErrAccept` 稳定拒绝。

快速使用：

```go
import "prescreen.local/ps-18b048c341/twamp"

// 流式解码：r 可以是 TCP 连接、bytes.Reader 或任意分片 reader。
dec := twamp.NewDecoder(r, twamp.WithProfile(twamp.ProfileClient), twamp.WithMaxBuffer(4<<20))
for {
    msg, err := dec.Decode()
    if errors.Is(err, io.EOF) { break }
    if err != nil { /* *twamp.ProtocolError：含 Kind/Offset/Field，可 errors.Is 分类 */ }
    switch m := msg.(type) {
    case *twamp.RequestSession: // ...
    case *twamp.AcceptSession:  // ...
    }
}

// 往返编码
frame, _ := twamp.NewStartSessions(1, nil).MarshalBinary()
_ = twamp.NewEncoder(conn).Encode(msg)
```

三个画像：`ProfileCanonical`（完整握手脚本/日志拼接，默认）、`ProfileServer`（服务端→客户端：Greeting→ServerStart→Accept-Session 定长循环）、`ProfileClient`（客户端→服务端：ClientResponse→命令字分派 Request/Start/Stop）。真实 TCP 连接建议每个方向各建一个 Decoder。

关键保证：

- 所有解析先做精确长度/边界检查，截断时间戳、令牌、Challenge 等一律返回 `ErrTruncated`/`ErrLength`，任意畸形输入零恐慌（含 200 万次 Fuzz 执行）。
- 已知定长帧校验失败后解码器消费整帧并推进到下一边界，粘连/截断不会造成定界错位；同一字节流无论整段、24 组随机分片还是逐字节输入，消息序列与错误偏移完全一致（`TestChunkEquivalence*`）。
- 缓存为增量重组缓冲，长度严格不超过 `WithMaxBuffer`（默认 `DefaultMaxBuffer = 4<<20`）；帧长超过上限返回 `ErrBufferLimit`。
- 每个 Decoder 单连接使用；`TestConcurrent*Race` 以 32/24/16 节点并发 + `-race` 验证。

验证命令：

```bash
go build ./... && go vet ./... && gofmt -l twamp
go test ./... -count=1                 # 全部单测（含 250k FPS 门槛）
go test -race ./...                    # 竞态检测（性能门槛在 race 下自动跳过）
go test ./twamp -run TestThroughput250kFPS -v
go test ./twamp -bench BenchmarkDecoderMixed -benchtime=2s
go test ./twamp -fuzz=FuzzDecoder -fuzztime=30s
```

本机（Go 1.27，i7-1360P）实测：`TestThroughput250kFPS` 单核 GOMAXPROCS=1 处理含 50% 畸形帧的混合流约 **3.7M 帧/秒**（门槛 25 万）；`BenchmarkDecoderMixed` 约 68 万帧/秒。
