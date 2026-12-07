# fgw-core：函数网关实例生命周期与并发排队调度核心库

纯 C++17、零第三方依赖的可嵌入核心库，面向「突发脉冲 + 长时段零流量」交替的
无服务器函数网关。库围绕**单调虚拟时钟**实现三套紧密交互的状态机：

1. 实例五态生命周期 `Cold -> Starting -> Ready -> Draining -> Terminated`，
   叠加软并发 `soft_concurrency`（负载均衡优选 + 扩容目标核算）与硬并发
   `hard_concurrency`（在途请求绝对红线）双上限。
2. 请求有界排队代理与冷启动合并：两级路由（先低于软上限的最轻 Ready，
   再未达硬上限的最轻 Ready）；饱和或无 Ready 副本时进入带容量与独立超时线的
   队列；积压触发扩容按 `ceil(queued / soft_concurrency)` 合并为增量冷启动槽，
   并受 `max_instances` 截断；超时请求即时出队并触发重算。
3. EWMA 短窗到达率 + `T_cold` 预热预测，以及 `idle_grace_period` 缩容至零
   宽限状态机：双归零启动倒计时，宽限期内任何到达立即中止；到期转
   `Draining` 拒收新流量，在途清空后才 `Terminated`。

所有时间均由驱动显式推进（整数纳秒虚拟时钟），核心不读取墙钟，因此同一脚本
在任何机器上产生完全一致的离散事件模拟结果；嵌入真实网关时把
`std::chrono::steady_clock` 的纳秒值喂给 `advanceTo()` 即可。

## 目录结构

```
include/fgw/time.hpp        # Time（int64 纳秒）与 ms/us/seconds 辅助
include/fgw/config.hpp      # Config、InstanceState、RequestStatus
include/fgw/listener.hpp    # Listener 事件回调（迁移/排队/派发/超时/宽限/扩容）
include/fgw/scheduler.hpp    # FunctionScheduler 公共 API 与数据结构
include/fgw/gateway.hpp     # 多函数 Gateway 注册表（header-only 门面）
src/scheduler.cpp           # 事件堆、三套状态机与全部调度逻辑
tests/test_scheduler.cpp    # 确定性 DES 测试（自研迷你断言，无第三方框架）
examples/des_demo.cpp       # 脚本化脉冲/超时/宽限/排空演示
CMakeLists.txt              # fgw_core 静态库 + fgw_tests + fgw_demo + ctest
```

## 构建与验证

要求 C++17 编译器（已用 g++ 15 / CMake 4 验证），无需任何第三方依赖或网络。

```bash
cmake -S . -B build
cmake --build build -j
ctest --test-dir build --output-on-failure
./build/fgw_tests      # 146k+ 项不变量/断言，全部通过
./build/fgw_demo       # 打印确定性事件轨迹，退出码 0
```

也可直接用编译器检查/运行（示例）：

```bash
g++ -std=c++17 -Wall -Wextra -Wpedantic -Iinclude \
    tests/test_scheduler.cpp src/scheduler.cpp -o /tmp/fgw_tests
/tmp/fgw_tests
```

已额外通过 `-fsanitize=address,undefined` 构建下的全套测试与演示（无报告）。

## 快速上手

### 确定性离散事件模拟

```cpp
#include "fgw/scheduler.hpp"
using namespace fgw;

Config cfg;
cfg.soft_concurrency   = 4;
cfg.hard_concurrency   = 8;
cfg.max_instances      = 16;
cfg.queue_capacity     = 256;
cfg.queue_wait_timeout = ms(3000);
cfg.cold_start_duration = ms(1500);   // T_cold
cfg.idle_grace_period  = seconds(10);

FunctionScheduler sched(cfg);
sched.advanceTo(ms(0));

// 同一时刻注入 20 个请求（可带服务时长，内核自动安排完成事件）
for (int i = 0; i < 20; ++i) {
    SubmitOptions opt;
    opt.service_time = ms(400);
    sched.submit(opt);
}
sched.advanceTo(ms(2000));   // 处理冷启动就绪、派发、完成等全部到期事件
```

### 嵌入真实网关

核心是单线程的；网关适配层串行化调用（或自行加锁）。两种完成模型：

- 模拟/自带服务时长：`SubmitOptions::service_time > 0`，内核在
  `dispatch + service_time` 自动产生完成事件。
- 真实函数执行：`service_time = 0`，函数调用结束时由网关回调
  `sched.completeRequest(request_id)`；时钟由适配层用单调时钟推进。

多函数场景使用 `fgw::Gateway`（`include/fgw/gateway.hpp`），每个函数拥有独立
的 `FunctionScheduler`、队列与状态机，`Gateway::advanceTo(t)` 统一推进。

### 可观测性

实现 `fgw::Listener`（或直接使用测试中的 `Recorder` 思路）即可获得：
实例状态迁移链、请求入队/派发/完成/超时/拒绝、宽限武装/取消/到期、
每次扩容决策的 `(target, created, live)`。`instances()`、`requests()`、
`queuedIds()`、`stats()`、`estimatedRatePerNs()` 提供只读快照。

## 关键语义与公式

- **两级路由**：每个请求先在 `Ready` 且 `in_flight < soft_concurrency` 的实例中
  选负载最轻（平局按实例 id）；若无，再在 `Ready` 且
  `in_flight < hard_concurrency` 中选最轻。`Draining`/`Starting`/`Cold`/
  `Terminated` 一律不接收新流量。
- **合并扩容**：每次调和以当前队列长度计算
  `reactive_target = ceil(queued / soft_concurrency)`，与预热目标取大并截断到
  `max_instances`；实际新建槽位为 `max(0, target - 已存活 Cold/Starting/Ready)`
  再受 `max_instances - 非终止实例数` 截断。同一脉冲内逐请求调和的累计结果
  恰为 `ceil(N / soft)`（被 `max_instances` 截断时为上限），杜绝逐请求惊群。
- **超时回收**：每个排队请求携带独立 `deadline = arrived + queue_timeout`
  （可按请求覆盖）；超时事件触发后立即从 FIFO 队列移除并置 `TimedOut`，
  随后的调和按缩小后的队列重算目标冷启动数；已派发请求的陈旧超时事件自动忽略。
- **预热预测**：短窗 `rate_window` 内到达率做 EWMA（`ewma_alpha`），并随虚拟
  时间以窗口为时间常数指数衰减、过期到达被裁剪；目标实例数
  `warm_target = clamp(max(min_warm_instances, ceil(ewma_rate * T_cold /
  soft_concurrency) + warm_redundancy), 0, max_instances)`。预测仅在短窗内
  仍有到达证据时生效，且在缩容至零已提交后不再自发拉起实例。
- **宽限与排空**：`queued` 与 `totalInFlight` 双零且存在可缩容实例时武装
  `idle_grace_period`（带世代号，旧定时器失效）；宽限期内任意 `submit`
  立即取消计时。到期后所有 `Ready -> Draining`，`Draining` 实例仅在
  `in_flight == 0` 时 `-> Terminated`；期间新到达由其他 Ready 或新建冷槽
  承载。管理面也可调用 `beginDrain()` 对当前 Ready 池执行同一排空路径。

## 测试覆盖（`tests/test_scheduler.cpp`）

| 用例 | 验证点 |
| --- | --- |
| `test_coalescing_precision` | 12 组 `N/soft` 参数表精确等于 `ceil(N/soft)`；`max_instances` 截断为 6 且就绪后恰好消化 `6*hard`；每条实例严格经过 `Cold -> Starting` |
| `test_tiered_routing_and_hard_limit` | 30 请求/soft2/hard4 的确定性负载向量 `[4×7,2]`；软优先→硬溢出选最轻；每步硬红线不变量 |
| `test_deterministic_soak` | 固定种子 LCG、2500 步交错到达/超时/长服务，每步执行账目与硬限不变量；压出上千次超时，终态全部收敛 |
| `test_queue_timeout_reclamation` | 队列满拒绝→超时释放→重新准入；整批超时后下一 wave 不重复建槽；按请求独立超时线依次触发 |
| `test_grace_cancel` | 双零武装（到期时刻精确）、窗口内到达取消、跨过旧到期点旧事件 no-op、完成后重新武装并最终缩容 |
| `test_grace_expiry_scale_to_zero_restart` | 到期后五态链完整、全部 Terminated；零流量后新请求使用全新实例 id 冷启动 |
| `test_graceful_drain_inflight` | 带在途的 `beginDrain`：Draining 拒收、新请求落到新实例、最后一个在途完成才 Terminated |
| `test_warm_prediction` | α=0.5 的 EWMA 精确值 `3.125e-9`；α=1 时 `ceil(6*T_cold/soft)+冗余 = 4` 的主动预热对 |
| `test_gateway_isolation` | 两函数调度器状态/id 序列互不干扰，统一推进时钟 |

每个驱动操作后 `checkInvariants()` 都会核对：每实例 `in_flight <= hard`、
`in_flight` 与处于 `Dispatched` 的请求数逐实例一致、`Cold/Starting/Terminated`
在途为 0、队列 id 唯一且状态合法、队列不超容量。

## 设计约束

- 仅使用 C++17 标准库；无第三方依赖、无网络/系统调用；核心不读取墙钟。
- 单线程事件循环模型；多线程嵌入由网关适配层加锁串行化。
- 实例记录保留至 `Terminated`（不回收 vector 槽位），便于审计与确定性回放；
  事件堆中的陈旧事件通过状态检查与宽限世代号惰性失效。
