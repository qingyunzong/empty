# ERPS v2（G.8032）协议内核

零第三方依赖的 C++17 嵌入式 Ethernet Ring Protection Switching v2 控制面实现。工程包含：

- 五大主状态状态机：`Idle`、`Protection`、`Manual Switch`、`Forced Switch`、`Pending`。
- 严格按 G.8032 优先级表裁决本地故障、管理命令与远端 R-APS。
- `Hold-Off`、`Guard`、`WTR`、`WTB` 四类虚拟时钟定时器。
- `RPL Owner`、`RPL Neighbour`、普通节点角色，东西向端口阻塞与 FDB Flush。
- `R-APS` 大端编解码、固定字段校验、截断/畸形帧拦截。
- 确定性的 4/5/6 节点虚拟环网仿真器，以及单点/双点断纤、FS 抢占、恢复回切测试。

核心库不使用堆分配、异常、RTTI 或任何外部库；`Engine` 的所有动作通过固定容量的 `Actions` 返回，便于在裸机或 RTOS 控制面中直接接入。

## 构建与测试

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Debug
cmake --build build -j
ctest --test-dir build --output-on-failure
```

也可以直接运行测试程序：

```bash
./build/erps_tests
```

## 目录

```text
include/erps/types.hpp          状态、角色、优先级、配置
include/erps/codec.hpp          R-APS PDU/帧定义与编解码接口
include/erps/state_machine.hpp  Engine、Action、定时器与端口控制接口
include/erps/ring_sim.hpp       虚拟环网仿真器
src/codec.cpp                   大端编解码与畸形拦截
src/state_machine.cpp           优先级裁决、状态迁移、定时器、端口/FDB
src/ring_sim.cpp                链路、消息延迟、R-APS 桥接、拓扑校验
tests/                          codec、状态机、4/5/6 节点环网测试
```

## 优先级裁决

`RequestClass` 的数值越小优先级越高，顺序与需求表完全一致：

```text
Clear > FS > R-APS(FS) > Local SF > Local Clear SF > R-APS(SF)
      > R-APS(MS) > MS > WTR/WTB Expires > R-APS(NR, RB) > R-APS(NR)
```

`Engine::effectiveRequestClass()` 将本地管理命令、本地 SF、恢复状态、两个环形端口上收到的远端请求一起比较，取最高优先级请求映射到主状态：

| 最高优先级请求 | 主状态 |
|---|---|
| `FS`、`R-APS(FS)` | `Forced Switch` |
| `Local SF`、`R-APS(SF)` | `Protection` |
| `Local Clear SF`、`WTR/WTB Expires` | `Pending` |
| `R-APS(MS)`、`MS` | `Manual Switch` |
| `Clear`、`R-APS(NR, RB)`、`R-APS(NR)` | `Idle` |

## 定时器语义

- `Hold-Off`：检测到本地 SF 后立即阻塞故障端口，但延迟 `R-APS(SF)` 发送与 FDB Flush，默认 0 ms。
- `Guard`：本地故障清除或 FS/MS 清除后启动，期间丢弃滞留在环上的旧 `R-APS(SF)` / `R-APS(NR)`；FS/MS 管理请求仍可穿透。
- `WTR`：RPL Owner 在收到故障清除后的 `R-APS(NR)` 时启动。WTR 期间 RPL 保持放开，故障端口保持阻塞；超时后才阻塞 RPL、发送 `R-APS(NR, RB)` 并 Flush。
- `WTB`：RPL Owner 清除本地 FS/MS，或观察到远端 FS/MS 清除时启动，默认 5500 ms（默认 Guard 500 ms + 5 s）。超时前不清除被切换端口的阻塞，避免多个手工切换点同时恢复形成环路。

定时器由调用方传入的毫秒虚拟时钟驱动。`Engine::onTick(now_ms)` 只处理已到期事件，`Engine::nextDeadline()` 可用于休眠调度。零时长 `WTR`/`WTB` 会归一化为 1 ms，避免恢复流程永久停在 `Pending`。

## 端口与角色

- `RPL Owner`：`Idle` 时阻塞 `rpl_port` 并周期发送 `R-APS(NR, RB)`；其他状态放开 RPL。
- `RPL Neighbour`：`Idle` 时阻塞 RPL 端；收到 `R-APS(NR, RB)` 后确认阻塞。
- 普通节点：`Idle` 时两个端口都转发。
- 本地 SF 端口始终阻塞；本地 FS/MS 目标端口仅在对应状态阻塞，清除后进入恢复保持，直到 `NR-RB`/WTB 完成。
- 进入 `Protection`、`Forced Switch`、`Manual Switch`、`Idle` 的拓扑变化各触发一次 FDB Flush；`Pending` 不改变拓扑。
- `R-APS(NR, RB)` 的 `DNF=1` 抑制接收侧 Flush；首次恢复帧使用 `DNF=0`，Idle 周期帧使用 `DNF=1`。

## R-APS 帧格式

编码为完整 50 字节以太网帧，最小可接受长度 50 字节，允许 64 字节以太网填充及最长 1518 字节：

| 偏移 | 长度 | 字段 |
|---|---|---|
| 0 | 6 | 目的 MAC `01-19-A7-00-00-<ring_id>` |
| 6 | 6 | 源 MAC |
| 12 | 2 | EtherType `0x8902`（网络字节序/大端） |
| 14 | 1 | MEL(3 bit) + Version(5 bit)，v2 = `0x01` |
| 15 | 1 | OpCode `0x28` |
| 16 | 1 | Flags，发送固定 `0x00`，接收默认忽略 |
| 17 | 1 | TLV Offset `0x20` |
| 18 | 1 | Request/State 高 4 bit + Sub-code 低 4 bit |
| 19 | 1 | `RB`、`DNF`、`BPR` 及保留位 |
| 20 | 6 | Node ID |
| 26 | 24 | Reserved 2 |

Request/State 取值：`NR=0x0`、`SF=0xB`、`FS=0xD`、`MS=0x7`、`Event=0xE`。

解码拒绝：空指针/截断、超长帧、错误 EtherType、错误目的 MAC、全零源 MAC、未知版本、错误 OpCode、错误 TLV Offset、未知 Request/State、非 Event 请求携带非零 Sub-code。可选严格模式额外拒绝非零 Flags、Status 保留位和 Reserved 2。

## 引擎用法

```cpp
#include "erps/state_machine.hpp"

erps::NodeConfig cfg{};
cfg.node_id = {0x02, 0, 0, 0, 0, 1};
cfg.role = erps::RingRole::RplOwner;
cfg.rpl_port = erps::Port::East;
cfg.timers.hold_off_ms = 10;
cfg.timers.guard_ms = 500;
cfg.timers.wtr_ms = 300000;
cfg.timers.wtb_ms = 5500;
cfg.raps_interval_ms = 5000;

erps::Engine engine(cfg, 0);
erps::Actions initial = engine.start(0);

// 将 Actions 中的 Transmit 编码发送、Block/Unblock 落到端口、
// FlushFdb 刷新转发表。随后把收到的 R-APS 交给：
erps::Actions a = engine.onRaps(rx_pdu, erps::Port::West, now_ms);
a = engine.onTick(now_ms);
```

本地事件接口：

```cpp
engine.onLocalFailure(erps::Port::East, now_ms);
engine.onLocalFailureClear(erps::Port::East, now_ms);
engine.onCommand(erps::Command::ForcedSwitch, erps::Port::West, now_ms);
engine.onCommand(erps::Command::Clear, now_ms);
```

## 仿真与测试覆盖

`RingSimulation` 将 `N` 个节点连成 `N` 条链路，链路 `i` 连接节点 `i` 的 East 与节点 `i+1` 的 West。R-APS 以可配置延迟逐跳投递并透明桥接；每个节点对同一源帧只处理/转发一次，并设置跳数上限，便于在出现临时全连通时观察而不产生无限风暴。

测试覆盖：

- Codec：四类请求、Event/Sub-code、大端布局、填充、全部截断长度、错误字段、严格保留位模式、v1/v2。
- 状态机：初始角色端口、Hold-Off、Guard 旧帧过滤、WTR 取消/超时、WTB、Clear 加速回切、FS/MS/SF 优先级、`NR-RB` 与 DNF Flush。
- 4 节点：单点断纤与回切、RPL 链路故障、FS 抢占保护态并回落到 SF。
- 5 节点：FS 抢占与 WTB 回切、双点断纤、顺序修复后恢复。
- 6 节点：单点断纤、R-APS 传播与广播无环。
- 所有环网场景在每个仿真毫秒断言数据面转发图无环；在稳态阶段断言全节点连通。

## 范围说明

- 每个 `Engine` 对应一个单环实例；多环/子环互联、R-APS 虚拟通道、非 revertive 模式未实现。
- `R-APS(Event)` 可编解码但不参与状态裁决。
- Node ID 按标准视为信息字段，不参与优先级比较。
