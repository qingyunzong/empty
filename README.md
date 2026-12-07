# 可嵌入 EIGRP DUAL 路由收敛状态机

零外部依赖的 C++17 库，实现 RFC 7868 风格的 EIGRP DUAL 拓扑表与逐前缀
收敛状态机。所有定时器由单调 `VirtualClock` 驱动，不依赖线程、睡眠或墙钟。

## 特性

- 每个前缀独立维护邻居拓扑项：`AD`、`CD = link_metric + AD`、可行距离
  `FD`、`PASSIVE/ACTIVE`、RFC 7868 QUERY 起源标志 `O` 以及
  `Reply Status` 64 位待回复位图。
- 严格可行条件 `AD < FD`（不满足等号）。
- PASSIVE 态后继失效或度量变差时，若有可行后继则本地无环路切换且不发送
  QUERY；否则先令 FD 等于当前计算距离，再进入 ACTIVE、设置待回复位并向
  有效邻居扩散 QUERY。
- ACTIVE 期间的新拓扑事件只更新拓扑项和起源标志，不提前选路；全部 REPLY
  到齐或邻居失效/复位清位后，选择最小 CD 作为新后继并重置 FD。
- QUERY 来自非后继时立即以当前后继信息 REPLY；来自后继且无可行后继时，
  QUERY 使用 split horizon，不向原后继回查。
- SIA 探活：邻居超过 `ActiveTimer / 2` 未回复时发送 `SIA-QUERY`；连续三次
  无 `SIA-REPLY` 或达到硬超时后复位该邻居、清除待回复位并暴露
  `SiaResetEvent` 给嵌入层。
- 确定性多路由器离散事件模拟器：支持链路度量、链路故障/恢复、静默节点、
  虚拟链路延迟和事件优先级。

## 构建与测试

```bash
cmake -S . -B build -DBUILD_TESTING=ON
cmake --build build
ctest --test-dir build --output-on-failure
```

作为子目录嵌入时链接 `eigrp::dual` 目标：

```cmake
add_subdirectory(path/to/eigrp_dual)
target_link_libraries(your_target PRIVATE eigrp::dual)
```

测试覆盖：

- 本地可行后继切换，且不进入 ACTIVE、不发送 QUERY；
- 多米诺 ACTIVE 扩散、REPLY 汇聚和无环路收敛；
- ACTIVE 期间叠加第二次故障，验证起源标志更新与收敛延迟；
- 三次 SIA-QUERY 无 SIA-REPLY、总超时、邻居复位与恢复；
- QUERY 来自后继时的 split horizon 和 REPLY 义务。

## 嵌入接口

```cpp
#include "eigrp/dual.hpp"

eigrp::VirtualClock clock;
eigrp::DualConfig config;
config.active_timer = 3000;
eigrp::DualRouter router(/*router id*/ 1, clock, config);

router.add_neighbor(2, 1);             // neighbor id, local link metric
router.receive_update(2, 10, 3);        // from, prefix, advertised distance (AD)
router.receive_query(2, 10);
router.receive_reply(2, 10, 5);

for (const eigrp::RoutingMessage& packet : router.take_outbox()) {
    // deliver packet asynchronously through the embedding's transport
}
if (router.next_deadline()) {
    // wake this router at the returned virtual-clock time and call tick()
}
router.tick();
```

`DualRouter` 不直接访问套接字或事件循环。入站报文通过 `receive_*` 注入，
出站 QUERY/REPLY/UPDATE/SIA 报文由 `outbox()` 取出；`tick()` 处理本前缀的
Active/SIA 定时器。`route(prefix)` 返回只读快照，包含拓扑项与
`reply_bitmap`。

### 重要时间参数

`DualConfig` 中：

- `active_timer`：SIA 探活节拍基准，首个 `SIA-QUERY` 在
  `active_timer / 2`。
- `sia_interval`：默认 `active_timer / 2`。
- `max_sia_queries`：默认 3。
- `active_timeout`：硬超时，默认 `2 * active_timer`，用于应对持续返回
  “仍然 ACTIVE”的 `SIA-REPLY` 而永远不发真正 `REPLY` 的邻居。

### QUERY 起源标志

`QueryOrigin` 按 RFC 7868 定义：

- `METRIC_INCREASE_DURING_ACTIVE = 0`
- `LOCAL_ORIGIN = 1`
- `SUCCESSOR_CHANGE_DURING_ACTIVE = 2`
- `SUCCESSOR_QUERY = 3`

## 多节点模拟器

`eigrp/simulator.hpp` 提供 `NetworkSimulator`，用于确定性验证：

```cpp
eigrp::NetworkSimulator network({}, /*delay*/ 1, /*start time*/ 0);
auto a = network.add_router();
auto b = network.add_router();
network.add_link(a, b, 1);
network.originate(a, 10, 0);
network.run_until_idle();

network.set_link_metric(a, b, 5);
network.fail_link(a, b);
network.set_router_silent(b, true);    // drop b's outbound packets
network.restore_link(a, b);
```

模拟器在 `(虚拟时间, 事件序号)` 上排序投递，同一输入总是产生相同输出。

## 目录

- `include/eigrp/virtual_clock.hpp`：单调虚拟时钟。
- `include/eigrp/dual.hpp`、`src/dual.cpp`：DUAL 拓扑表与状态机。
- `include/eigrp/simulator.hpp`、`src/simulator.cpp`：离散事件模拟器。
- `tests/test_dual.cpp`：无第三方测试框架的确定性测试。
