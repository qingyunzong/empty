在 Linux 内核服务网格与边车代理加速中，`sockmap`/`sockhash` 配合 `SK_MSG` 与 `SK_SKB` 裁决程序绕过完整 TCP/IP 协议栈，直接在同机套接字的发送/接收队列之间完成零拷贝字节流重定向，并通过 `msg_apply_bytes`、`msg_cork_bytes`、`msg_pull_data` 与 `msg_push_data`/`msg_pop_data` 实现协议头改写与帧边界对齐。请在当前仓库中用纯标准库 C++17 实现一个可嵌入数据平面的 `sockmap`/`sockhash` 零拷贝套接字消息重定向与 Scatterlist 字节流引擎库（零外部依赖，提供 CMake 构建与公共头文件接口，开启 `-Wall -Wextra -Wconversion -Werror`）。

核心要求如下：
1. `sockmap` 与 `sockhash` 映射表及套接字生命周期绑定：实现定长数组 `sockmap` 与四元组哈希表 `sockhash`，支持将已建立连接的虚拟套接字句柄挂载到多个映射槽位；当套接字进入关闭（`TCP_CLOSE`）或错误态时，自动从所有关联映射中原子摘除并唤醒或取消挂起的对端重定向消息，严禁悬空指针或重复摘除。
2. 分散-聚集列表（Scatterlist `sk_msg`）与零拷贝切片操作：维护由多个非连续页片段构成的 `sk_msg` 环形散列表，完整实现 `msg_pull_data(start, end)`（仅将跨越片段边界的目标区间线性化拷贝至连续视图并更新 `data`/`data_end`）、`msg_push_data(start, len)`（插入协议头并调整片段偏移与总长）、`msg_pop_data(start, len)`（原地裁剪指定字节区间并回收空片段，拒绝越界参数）。
3. `SK_MSG` 裁决状态机与 `cork`/`apply` 字节流语义：实现 `SK_PASS`、`SK_DROP`、`SK_REDIRECT`（支持 `BPF_F_INGRESS` 投递至对端接收队列与默认投递至对端发送队列）三种裁决；完整实现 `msg_apply_bytes(bytes)`（对当前及后续写入的前 `bytes` 字节免再次触发策略直接沿用上次裁决，跨多个 `send` 调用递减计数）与 `msg_cork_bytes(bytes)`（暂存不足 `bytes` 字节的半包直至攒满再统一触发裁决，若对端关闭或缓冲超限须安全冲刷或报错）。
4. 背压、环形重定向防死锁与自重定向保护：为每个套接字维护有界发送/接收队列水位；当目标队列满时挂起待投递消息并进入可恢复背压态（`EAGAIN`），在对端消费释放空间后按 FIFO 顺序自动续传，绝不乱序或丢字节；检测 A->B->A 同步递归重定向死锁链，通过异步队列解耦并限制单次调度深度。
5. 验收与测试：提供覆盖跨多片段 `pull`/`push`/`pop` 字节级一致性、`apply_bytes` 跨写入流免检透传、`cork_bytes` 半包攒批与连接关闭清理、目标队列满背压续传与保序、以及并发摘除防悬空与双端互重定向防死锁的 C++ 自动化测试套件。
