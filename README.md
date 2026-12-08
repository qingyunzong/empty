# sshwire — SSH2 流式重组与编解码包

`prescreen.local/ps-961396874e/sshwire` 为堡垒机协议审计中间件提供可导入的
SSH 传输层（RFC 4253）流式状态机与 RFC 4251 二进制原语编解码，面向旁路重组、
任意字节切分喂入与零分配复用场景。

## 能力

- 任意切分喂入：`Write` 接受逐字节或大块片段，内部单一连续缓冲 + 前置压缩，
  多包拼接不会在缓冲边界回绕丢包。
- 版本交换状态机：兼容 LF 与 CRLF、跳过 RFC 4253 允许的前置 banner 行；
  超过 255 字节（含终止符）的版本行精确报 `ErrVersionTooLong`，畸形行报
  `ErrMalformedVersion`，可选择将非 `SSH-` 行判为致命错误。
- 二进制包状态机：严格分离 `Payload` 与 `Padding`，可选剥离 MAC；对保留位置位、
  `packet_length` 超上限、`padding_length < 4`、`padding_length >= packet_length`、
  块大小不对齐、零长度帧等所有自相矛盾长度精准报错，绝不 panic。
- 错误恢复 / 终止：结构化缺陷进入失败终态，可用 `Reset()` 零分配重同步新流；
  数据暂缺返回可恢复的 `ErrTruncated`，继续喂入即可。
- RFC 4251 原语：`Cursor` 提供 byte/bool/uint32/uint64/string/name-list/mpint
  的边界检查读取；mpint 严格校验最小规范编码（冗余 `0x00`/`0xff`、单字节 `0x00`
  均报 `ErrMalformedMPInt`），并提供零分配量级访问器与 `math/big` 访问器。
- KEXINIT（RFC 4253 §8）与渠道开关控制帧（RFC 4254 §5.1：OPEN / CONFIRMATION /
  FAILURE / WINDOW_ADJUST / EOF / CLOSE）的严格解析。
- 编码端：`Encoder` / `EncodePacket` 按块大小自动计算最小填充并注入随机填充，
  附 `AppendMPInt`、`AppendNameList` 等追加式原语。

## 两种读取 API

- `NextPacket() (Packet, error)`：惯用错误返回，适合一般代码。
- `Poll(*Packet) int`：热路径零分配 API，返回 `StatusOK` / `StatusNeedData` /
  `StatusProtocolError`，避免非内联调用边界的 `error` 接口装箱。预分配的错误
  对象使成功与“数据不足”路径完全无分配。

## 快速示例

```go
r, _ := sshwire.NewReader(
    sshwire.WithBlockSize(8),      // 块密码对齐；"none" 用默认 1
    sshwire.WithBufferSize(1<<20), // 预置大缓冲保持零分配
)

// 任意切分喂入（例如每个 TCP 段一次）
_, _ = r.Write(segment)

var pk sshwire.Packet
for r.Poll(&pk) == sshwire.StatusOK {
    switch pk.Type {
    case sshwire.MsgKEXInit:
        kex, err := sshwire.ParseKEXInit(pk.Payload)
        _ = kex // 名称列表别名 pk.Payload，零拷贝
        _ = err
    case sshwire.MsgChannelOpen, sshwire.MsgChannelClose:
        msg, err := sshwire.ParseChannelControl(pk.Payload)
        _ = msg
        _ = err
    }
}
if err := r.Err(); err != nil {        // StatusProtocolError 后取哨兵错误
    if errors.Is(err, sshwire.ErrBadPaddingLength) { /* 终止或 Reset */ }
}
```

## 包结构

- `sshwire/errors.go`：哨兵错误与带流偏移的 `ProtocolError`。
- `sshwire/reader.go`：流式 `Reader` 状态机、版本交换、包重组、`Poll`/`NextPacket`。
- `sshwire/wire.go`：RFC 4251 `Cursor`、mpint 与 name-list 解析。
- `sshwire/writer.go`：追加式原语、mpint 规范化编码、`Encoder` 包构建器。
- `sshwire/messages.go`：KEXINIT 与渠道控制帧解析。
- `*_test.go`：单元测试、fuzz 目标、零分配断言、吞吐基准。

## 验证

```sh
go test ./...                                   # 单元测试
go test -race ./...                             # 竞争检测
go test -fuzz=FuzzStreamingEquivalence .        # 任意切分 vs 独立参考解析器
go test -fuzz=FuzzMPIntRoundTrip .              # mpint 编解码差分
go test -fuzz=FuzzKEXInit .                     # KEXINIT 截断/回环
go test -fuzz=FuzzChannelControl .              # 渠道帧回环
go test -bench=. -benchmem .                    # 吞吐与零分配基准
```

单核基准（参考机器 Intel i7-1360P）：大块喂入约 6.4 GB/s、128 字节碎裂喂入约
4.6 GB/s，热路径 `0 allocs/op`，均显著高于 1.0 GB/s 目标。
