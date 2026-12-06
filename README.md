# pNFSv4.1 布局状态机与区间冲突协调库

一个仅依赖 C++17 标准库的可嵌入实现，用于模拟/承载 RFC 8881 pNFS 元数据服务器中的
`LAYOUTGET`、`LAYOUTRETURN`、`LAYOUTCOMMIT`、`CB_LAYOUTRECALL`、序列号屏障、
跨客户端区间冲突、召回超时 Fence 与 DS 令牌失效。

## 构建与测试

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel
ctest --test-dir build --output-on-failure
```

CMake 目标默认开启：

```text
-Wall -Wextra -Wconversion -Werror
```

测试不依赖 GoogleTest 等第三方框架，直接运行 `build/pnfs_layout_tests` 也可。

## 目录

- `include/pnfs/layout_state_machine.hpp`：公共类型与 `PnfsLayoutCoordinator` API。
- `src/layout_state_machine.cpp`：区间运算、布局集合、序列号、召回、提交与 Fence 实现。
- `tests/layout_state_machine_test.cpp`：确定性单元测试、竞态全排列与随机重排测试。

## 核心模型

- 字节区间使用半开区间 `[offset, offset + length)`，并检查 `offset + length` 溢出。
- 布局按 `(client_id, file_handle)` 索引；同一客户端的同模式重叠/相邻区间会合并，
  READ 与 RW 重叠时由更强的 RW 模式保持连续分区。
- Partial `LAYOUTRETURN` 从原区间中切除归还范围，最多生成左侧和右侧两个剩余段，
  并保留 `IOMODE`、`return_on_close`、状态 ID 与 DS 令牌关联。
- `return_on_close=true` 的布局可由 `closeFile()` 在 CLOSE 语义下批量释放；
  不带该标志的布局继续保留。
- `StateId` 包含 RFC 风格的 `uint32_t seqid` 与 12 字节 `other`。每个 MDS 布局代次
  使用单调递增 `seqid`；旧 seqid 返回 `NFS4ERR_OLD_STATEID`，未来或不匹配的
  stateid 返回 `NFS4ERR_BAD_STATEID`。
- 关键协议错误码采用 RFC 8881/XDR 数值，例如：
  `NFS4ERR_OLD_STATEID=10024`、`NFS4ERR_BAD_STATEID=10025`、
  `NFS4ERR_NOMATCHING_LAYOUT=10060`、`NFS4ERR_RECALLCONFLICT=10061`。

## 竞态协调流程

1. `layoutGet()` 校验区间、模式、客户端租约和 `observed_state_id.seqid`。
2. 若同一客户端存在未完成且区间重叠的召回，或请求携带召回前的旧 seqid，则返回
   `NFS4ERR_RECALLCONFLICT`。
3. 跨客户端检测到不兼容重叠（READ/READ 可共存，其余 READ/RW、RW/RW 重叠冲突）时，
   MDS 为受害客户端创建 `CB_LAYOUTRECALL` 事件，推进该 `(client, file)` 的序列屏障，
   并把回调放入 `drainCallbackEvents()` 输出队列。
4. 网络层可任意重排/延迟回调投递、旧在途 `LAYOUTGET`、`LAYOUTRETURN` 和重试
   `LAYOUTGET`。协调器用确定性逻辑处理所有到达顺序。
5. 客户端按召回范围执行 Partial `LAYOUTRETURN` 后，召回标记完成，原区间分裂为左右段；
   冲突方重试 `LAYOUTGET` 即可获得重叠区间。
6. `layoutCommit()` 校验 RW 布局、当前 seqid 和有效 DS 令牌，并在互斥锁内用
   `max(file_size, last_write_offset)` 原子推进 MDS 文件大小；乱序提交不会使 EOF 回退。
7. `expireRecalls(now_ms)` 处理超过 `recall_timeout_ms` 的召回：吊销客户端全部活跃布局、
   使相关 DS 令牌失效、记录 `FenceEvent`，并将召回置为 `Fenced`。
8. `disconnectClient()` 立即执行同样的租约 Fence，用于模拟客户端断连吊销。

“忘返客户端”场景由 `reportCallbackResult(recall_id, NFS4ERR_NOMATCHING_LAYOUT, now)`
覆盖：MDS 协调删除客户端声称已遗忘的召回区间，撤销对应完整布局的 DS 令牌，并将召回
标记为 `Reconciled`。

## 测试覆盖

- 区间合并、差集/分裂与溢出检查。
- 同客户端 READ/RW 升级、同模式合并、Partial Return 左右分裂和 `return_on_close`。
- seqid 单调、旧 stateid、未来 stateid、错误 `other`、乱序提交与 EOF 原子推进。
- 多客户端 READ/READ 共存、READ/RW 与 RW/RW 冲突、条带迁移召回。
- 召回正常返回、重复返回、忘返客户端、超时 Fence、DS 令牌失效和断连吊销。
- 对 `CB_LAYOUTRECALL`、召回前在途 `LAYOUTGET`、Partial `LAYOUTRETURN`、超时检查和
  冲突方重试的 5 个事件做全部 `5! = 120` 种投递排列，并额外运行 64 组种子随机重排；
  每个事件后检查跨客户端 RW 不重叠和活跃 DS 令牌一致性。

## 嵌入说明

库本身不创建线程、不发起网络 I/O，也不依赖第三方库；所有时间均由 `now_ms` 逻辑时钟
注入，便于确定性测试和重放。`PnfsLayoutCoordinator` 内部使用 `std::mutex` 保护状态，
传输层只需取出回调事件并在网络消息到达时调用对应的 `deliverCallback()`、
`layoutReturn()` 或 `reportCallbackResult()`。
