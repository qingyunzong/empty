实时音视频与穿透网关依赖 STUN（RFC 8489）与 TURN（RFC 8656）中继服务器为对称型 NAT 后的客户端分配公网中继地址：客户端通过长期凭证（Long-Term Credential，HMAC-SHA1 覆盖至 `MESSAGE-INTEGRITY` 之前的消息体并含 `FINGERPRINT` CRC-32 异或 `0x5354554E`）建立 `Allocation`，随后通过 `CreatePermission` 按对端 IP（不含端口）授权单向过滤表，或通过 `ChannelBind` 将 4 字节精简头部的 `ChannelData` 编号（`0x4000–0x7FFF`）绑定到特定 `(PeerIP, PeerPort)` 以大幅降低封装开销。请为媒体中继网关实现一套可导入的 Go STUN/TURN 协议解析与中继状态机包（仅依赖 Go 标准库）。必须实现：1）严格实现 STUN/TURN 线协议编解码（20 字节固定头含魔数 `0x2112A442`、96 位 Transaction ID、4 字节对齐 TLV 属性、`XOR-MAPPED-ADDRESS` 与 `XOR-PEER-ADDRESS` 异或编码、`MESSAGE-INTEGRITY` 及 `FINGERPRINT` 严格校验与重算，以及 `ChannelData` 4 字节帧与 STUN 帧通过首字节高两位 `00` vs `01` 复用分流）；2）完整实现 `Allocation` 生命周期管理：5 元组唯一性校验、401 Unauthorized + `NONCE`/`REALM` 挑战与 Nonce 过期轮转（438 Stale Nonce）、`LIFETIME` 续期与 `LIFETIME=0` 立即销毁、`EVEN-PORT` 与 `RESERVATION-TOKEN` 偶数/相邻奇偶端口预留机制；3）实现权限表（300 秒过期）与 `ChannelBind`（600 秒过期，自动刷新对应 IP 权限，禁止在未过期前将同一通道号重绑至不同对端或将同一对端重绑至不同通道号，违者返回 400 Bad Request），完成 `Send`/`Data` Indication 与 `ChannelData` 双向转发过滤。测试须覆盖完整 401 鉴权握手、权限拦截未授权对端包、`ChannelBind` 冲突拒绝、`EVEN-PORT` 预留兑现以及 `FINGERPRINT` 损坏拒收。

## 实现结构

仅依赖 Go 标准库，分为两个可导入包：

- `stun/` — RFC 8489 线协议编解码
  - `Message`/`Attribute`/`AddrValue`：20 字节固定头（魔数 `0x2112A442` + 96 位 Transaction ID）、4 字节对齐 TLV 属性的严格 `Unmarshal`/`Marshal`
  - `XOR-MAPPED-ADDRESS`、`XOR-PEER-ADDRESS`、`XOR-RELAYED-ADDRESS` 异或编解码（IPv4/IPv6）
  - `MESSAGE-INTEGRITY`（HMAC-SHA1，按 RFC 8489 §14.6 调整头部长度）与 `FINGERPRINT`（CRC-32 异或 `0x5354554E`，强制为末位属性）的严格校验与重算，`LongTermKey` 派生 MD5 长期凭证
  - `ChannelData` 4 字节帧编解码与 `Demux`：首字节高两位 `00` → STUN、`01` → ChannelData
- `turn/` — RFC 8656 中继状态机
  - `Server.HandleClientPacket` / `HandlePeerPacket`：入口分流与双向转发
  - Allocation 生命周期：5 元组唯一（重复返回 437）、401 + `NONCE`/`REALM` 挑战、过期 Nonce 返回 438 并轮转、`LIFETIME` 续期/上限钳制、`LIFETIME=0` 立即销毁并回收端口
  - `PortPool`：`EVEN-PORT` 分配偶数端口并返回 `RESERVATION-TOKEN`，二次 Allocate 凭 token 取相邻奇数端口（单次有效）
  - 权限表 300 秒、`ChannelBind` 600 秒且自动刷新同 IP 权限；通道号/对端双向冲突返回 400
  - `Send`/`Data` Indication 与 `ChannelData` 转发均经权限过滤；时钟可注入（`Config.Now`），`Sweep` 清理过期状态

## 测试

```sh
go test -race ./...
```

覆盖完整 401 鉴权握手（含 441 错误凭证、438 Nonce 轮转）、未授权对端包拦截、`ChannelBind` 双向冲突拒绝与刷新、`EVEN-PORT`/`RESERVATION-TOKEN` 预留兑现、`FINGERPRINT` 损坏拒收（400）、权限/通道过期及 RFC 5769 XOR 地址向量。
