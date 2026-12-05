# RDMA Verbs 内存保护与队列调度核心

`include/rdma_sim/rdma_core.hpp` 是仅依赖 C++17 标准库的可嵌入头文件核心；
`src/rdma_core.cpp` 提供静态库编译锚点，`tests/test_rdma_core.cpp` 包含 18 个
确定性场景、292 项检查。

## 构建与测试

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Debug
cmake --build build --parallel
ctest --test-dir build --output-on-failure
```

库与测试目标均启用：

```text
-Wall -Wextra -Wconversion -Werror
```

## 核心对象

- `rdma_sim::MemoryProtection` / `rdma_sim::RdmaFabric`：创建 PD、注册/失效 MR、
  轮换 LKey/RKey，并持有 QP。
- `rdma_sim::MemoryRegion`：保存模拟 VA、长度、`pd_id`、当前 `lkey/rkey`、
  `access_flags` 和后备字节数组。
- `rdma_sim::QueuePair`：实现 `RESET -> INIT -> RTR -> RTS -> SQE/ERR` 状态机，
  以及有界环形 `SQ/RQ/CQ`。
- `rdma_sim::Sge`、`WorkRequest`、`RecvWorkRequest`、`WorkCompletion`：Verbs 风格
  的 SGL、WR 与 WC 数据结构。

## 最小流程

```cpp
#include "rdma_sim/rdma_core.hpp"

using namespace rdma_sim;

RdmaFabric fabric;
PdId pd = fabric.create_pd();

MemoryRegion& source = fabric.register_region(
    pd, 4096, IBV_ACCESS_LOCAL_WRITE | IBV_ACCESS_REMOTE_WRITE);
MemoryRegion& destination = fabric.register_region(
    pd, 4096, IBV_ACCESS_REMOTE_WRITE | IBV_ACCESS_REMOTE_READ);

QpConfig local_config{};
local_config.qp_num = 1;
local_config.pd_id = pd;
QpConfig remote_config = local_config;
remote_config.qp_num = 2;

QueuePair& local = fabric.create_qp(local_config);
QueuePair& remote = fabric.create_qp(remote_config);
local.transition_init();
remote.transition_init();
connect_qps(local, remote);

WorkRequest write{};
write.wr_id = 1;
write.opcode = WcOpcode::RdmaWrite;
write.send_flags = IBV_SEND_SIGNALED;
write.sgl.push_back(Sge{source.address(), 64, source.lkey()});
write.remote_addr = destination.address();
write.rkey = destination.rkey();

local.post_send(write);
WorkCompletion completion{};
if (local.poll_cq(completion) && completion.status == WC_SUCCESS) {
    // 数据已按 SGL 顺序写入 destination。
}
```

## 错误映射

| 违规场景 | WC 状态码 |
| --- | --- |
| 未知 LKey、LKey 属于其他 PD、本地写权限缺失 | `WC_LOC_PROT_ERR` |
| 本地 SGL 越界、SGE 数量或长度非法 | `WC_LOC_LEN_ERR` |
| 旧/已失效 RKey、远端权限不足、远端地址越界 | `WC_REM_ACCESS_ERR` |
| 对端 RQ 为空的 `SEND` 或 `RDMA_WRITE_WITH_IMM` | `WC_RNR_RETRY_EXC_ERR` |
| `RDMA_READ`/`ATOMIC_CAS` 超过 `max_rd_atomic` | `WC_LOC_RDD_VIOL_ERR` |
| QP 进入 `ERR` 后冲刷未完成 SQ/RQ WR | `WC_WR_FLUSH_ERR` |

任何执行失败都会向 CQ 写入失败 CQE，即使 WR 未设置 `IBV_SEND_SIGNALED`。
失败后 QP 进入 `ERR`，当前 WR 返回精确错误码，其余尚未执行或仍在途的 SQ WR
以及已 posted 的 RQ 描述符收到 `WC_WR_FLUSH_ERR`。

## 顺序与信号语义

- 同一 QP 的 SQ 按入队顺序执行；多段 SGL 先解析并校验每段 LKey、PD、边界和权限，
  再按顺序拼接/散布复制。
- `RDMA_READ` 在其前面的写 WR 完成内存可见性后才复制远端数据并生成完成。
- 未设置 `IBV_SEND_SIGNALED` 的成功 WR 不产生 CQE，但其 SQ 槽位保留到后续带信号
  WR 完成；该带信号完成会隐式回收序号不大于它的全部 SQ 槽位。
- `RDMA_WRITE_WITH_IMM` 在数据写入后消耗对端队首 RQ 描述符，并在对端 CQ 产生
  `WcOpcode::RecvRdmaWithImm` 完成和立即数。
- 确定性批量调度可使用 `enqueue_send()`、`pump_sq()` 与 `complete_pending_reads()`；
  `post_send()` 是“入队并驱动到完成”的便捷接口。

## 测试覆盖

- PD/MR 注册、数据读写、`INVALIDATE_MR` 与 LKey/RKey 版本轮换。
- 跨 PD LKey、本地 SGL 越界、旧 RKey、失效 RKey、远端写权限和远端越界拦截。
- 多段 SGE 的 `RDMA_WRITE`、保序重叠写与 `RDMA_READ` 可见性。
- `IBV_SEND_SIGNALED` 的 CQE 数量、错误 CQE 和 SQ 槽位回收。
- 多段 `SEND/RECV`、`RDMA_WRITE_WITH_IMM` 消耗 RQ 与立即数 CQE。
- `ATOMIC_CAS` 成功、比较失败、原子权限拦截。
- `max_rd_atomic=1` 时第二个 READ 触发 `WC_LOC_RDD_VIOL_ERR` 并冲刷前一个 READ。
- 坏请求后的 SQ/RQ 级联 `WC_WR_FLUSH_ERR` 与 QP `ERR` 状态。
