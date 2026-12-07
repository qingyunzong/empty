# 嵌入式 HPCC 遥测解析与拥塞窗口状态机内核

零外部依赖（仅 C++17 标准库）的 HPCC 发送端内核：解析交换机写入的带内遥测
（INT），在单 RTT 内估算瓶颈归一化在途字节比，驱动快速反应窗口与冻结的参考
窗口两级状态机，配合流体网络仿真验证多流公平收敛、队列趋零与畸形 INT 安全降级。

## 构建与测试

```sh
cmake -S . -B build
cmake --build build -j
ctest --test-dir build --output-on-failure
./build/hpcc_demo
```

`hpcc` 是 INTERFACE 目标，内核为纯头文件，可直接嵌入协议栈；编译开启
`-Wall -Wextra -Wpedantic -Wshadow -Wconversion`，无告警，并通过
AddressSanitizer / UndefinedBehaviorSanitizer。

## 目录结构

- `include/hpcc/hpcc.h`：内核。`IntHop` 为单跳 INT 元组，`HpccEngine::onAck`
  输入一份 ACK 的全部跳记录与 `ack_seq`，返回 `AckDecision`。
- `sim/fluid_sim.hpp`：无依赖流体仿真器，按 RTT 内多个 ACK 块推进发送、瓶颈
  服务、排队与 INT 快照，支持流的动态启停与多跳路径。
- `tests/test_hpcc.cpp`：15 组、75 项断言的单元 + 仿真测试（CTest 注册）。
- `sim/hpcc_demo.cpp`：动态启停场景演示程序。

## 遥测与利用率

对每份 ACK 的每跳 `(hop_id, tx_bytes, q_len, ts_ns, link_bw)`，与该跳上一份
记录做差（单位换算为秒）：

```
tx_rate = delta_tx_bytes / delta_ts
u_j     = min(q_len, prev_q_len) / (link_bw * base_rtt) + tx_rate / link_bw
u_max   = max_j u_j
U       = (1 - alpha) * U + alpha * u_max
```

健壮性处理（均通过 `AckDecision::degrade_flags` 与 `Stats` 上报，不静默吞掉）：

- 零时间差：`delta_ts == 0` 时复用上一跳速率，置 `kZeroDeltaTime`，不做除零。
- 时间戳 / 计数器回绕：无符号回绕天然正确，可配置低位宽 `timestamp_mask` /
  `tx_counter_mask`，回绕置 `kTimestampWrap` / `kCounterWrap`。
- 跳数变化：新跳置 `kHopAdded`（无历史时仅用队列项），消失跳置 `kHopRemoved`
  并裁剪状态表；重复 `hop_id` 置 `kDuplicateHop` 且只计一次；超出 `max_hops`
  置 `kHopTableFull`。
- 畸形 INT：空遥测置 `kEmptyInt`，`link_bw == 0` 置 `kZeroBandwidth`；当整份
  ACK 无有效跳时拒绝并保持窗口状态不变，后续合法 ACK 可正常恢复。

## 窗口状态机

快速反应与参考窗口冻结严格分离：

```
W = W_c * eta / U          （U 钳下限避免除零；未超载再叠加 W_AI = stage * ai_step）
W = clamp(W, W_min, BDP_max)
```

- 每份 ACK 都即时更新 `W`，但**不**提前改写 `W_c`。
- 仅当 `ack_seq > last_update_seq`、首次同步或 `force_recompute`（快速重算）时，
  才同步 `W_c = W` 并推进 `last_update_seq`；重复 ACK 期间 `W_c` 保持冻结。
- 同步点上若 `u_max >= eta` 判定超载，阶段 `stage` 归零并记录拥塞事件；连续
  `max_stage` 次未超载则 `stage` 加一（钳于 `max_stage`），实现加性加速探测。
- `onLoss` 提供丢包减半并同步参考窗口的标准降级入口。

## 仿真验证场景

- 4 流共享 10 Gbps 瓶颈：尾部 Jain 公平指数 ≈ 1.000，窗口最大/最小比 ≤ 1.10，
  链路利用率 ≥ 0.99，尾部平均队列约个位数字节（BDP = 100 KB）。
- 动态启停：流在不同 RTT 加入/退出，剩余流重新公平收敛并回收带宽，队列回落。
- 多跳路径：接入跳 + 瓶颈跳，最慢跳主导 `u_max`，结论与单瓶颈一致。
- 畸形注入：仿真进行中注入零带宽 INT，窗口状态不被扰动，随后合法 ACK 恢复。
