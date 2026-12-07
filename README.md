轻量级微虚拟机（Firecracker / Kata 风格）的宿主机代理与客户机初始化进程之间通过 VirtIO `vsock` 建立无网络协议栈依赖的多路复用流通道；一旦信用窗口回绕计算偏差、半关闭标志交错或客户机重置遗留孤儿流，通道便会陷入永久背压死锁。请交付可嵌入微虚拟机通道代理的零第三方依赖 C++17 `vsock` 流式传输协议核心库。

库须遵循 VirtIO `vsock` 规范实现三项逻辑：1）44 字节小端帧头编解码：解析与封装 `virtio_vsock_hdr`（源/目的 `cid` 与端口、载荷长、`type`、`op`、`flags`、`buf_alloc`、`fwd_cnt`），支持 `REQUEST`/`RESPONSE`/`RST`/`SHUTDOWN`/`RW`/`CREDIT_UPDATE`/`CREDIT_REQUEST`，校验保留 CID 与帧长上限并拒绝未知操作码；2）无符号 32 位模算术信用流控：每条流维护本地接收环容量 `buf_alloc`、已交付字节 `fwd_cnt` 与已发字节 `tx_cnt`，精确核算对端剩余信用 `peer_buf_alloc - (tx_cnt - peer_fwd_cnt)`；严禁超额发帧，信用耗尽时挂起载荷并发送 `CREDIT_REQUEST`，收到 `CREDIT_UPDATE` 后按序恢复，且仅在应用消费接收缓冲后推进 `fwd_cnt`；3）全双工与半关闭状态机：管理四元组会话从建连、流传输、独立读/写半关闭（`RCV_SHUTDOWN`/`SEND_SHUTDOWN`）到重置回收的全周期，拒向已关闭写方向继续发送，并在对端重置时批量发 `RST` 清理孤儿连接。

通过 32 位回绕边界、背压信用唤醒、双向半关闭及批量重置清理测试完成验证。
