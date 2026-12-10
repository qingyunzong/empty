高性能分布式文件存储代理在旁路审计封装后的 SMB Direct（MS-SMBD）控制与数据帧流时，原有解析器遇到协商头版本范围倒置、数据偏移小于二十四字节固定头、数据长度与剩余字节数冲突、信用授予数为零的非法组合以及半包截断时，出现存储通道卡死和越界崩溃。

请为该文件存储代理在当前仓库实现一个可导入的 Go 编解码包组件（供代理服务直接嵌入调用），处理 SMB Direct 流式编解码，满足以下验收目标：
1. 完整支持协商请求应答头与数据传输控制头的解码与往返编码，对非法协议版本、零或倒置版本范围、数据偏移与长度越界、非法信用与标志位组合及截断输入稳定拒绝且无崩溃。
2. 同一字节流按整段、随机分片与逐字节喂入所得帧序列和拒绝点完全等价，多存储连接并发解码通过竞态检测。
3. 单连接缓存严格受限于可配置上限（默认不超过四兆字节），单核解析连续混合存储流时吞吐稳定达到每秒二十五万帧以上，并提供覆盖畸形对抗、分片等价、并发与单核性能的测试。

## 组件使用（`smbd` 包）

包路径：`prescreen.local/ps-aa100a8fb9/smbd`

```go
// 每个连接方向各建一个解码器：客户端侧 RoleInitiator（协商请求开头），
// 服务端侧 RoleAcceptor（协商应答开头）。
d := smbd.NewDecoder(smbd.RoleInitiator, smbd.WithMaxBuffer(4<<20)) // 上限可配，默认 4MiB

frames, err := d.Feed(chunk) // 任意分片喂入；协议违规返回稳定错误并永久失败
if err != nil { /* errors.Is(err, smbd.ErrVersionRange) 等哨兵错误可判定拒绝原因 */ }

if err := d.Close(); errors.Is(err, smbd.ErrTruncated) { /* 半包截断 */ }

// 编码 / 往返
raw, err := smbd.Marshal(&smbd.DataTransfer{CreditsGranted: 1, Data: payload})
err = smbd.NewEncoder(w).Encode(frame)
```

- 帧类型：`*smbd.NegotiateRequest`、`*smbd.NegotiateResponse`、`*smbd.DataTransfer`。
- 解码器按连接方向使用，单个解码器不可并发共享；多连接各自持有解码器即可并发（`go test -race` 验证）。
- 测试：`go test ./...`（畸形对抗、分片等价、并发、单核吞吐断言）；`go test -race ./...`；`go test -fuzz FuzzDecoder -fuzztime 30s ./smbd/`；`go test -bench . ./smbd/`。
