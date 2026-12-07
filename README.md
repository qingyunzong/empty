# 层级 I/O 成本权重调度器

面向多租户容器宿主机存储隔离的零外部依赖 C++17 嵌入式内核。调度器以
`cgroup v2` 风格的层级归一化虚拟时间为核心，在租户、服务和叶子控制组
任意深度嵌套时保持工作守恒的权重隔离，并根据设备读写尾延迟动态调节全局
虚拟时钟速率。

## 模型

- 每个控制组配置 `weight`（`1..10000`）与突发债务上限。根组
  `hweight_inuse = 1.0`；活跃子组的归一化权重为
  `hweight_child = hweight_parent * weight_child / sum(weight_active_siblings)`。
  因而所有活跃叶子的 `hweight_inuse` 之和始终为 1，不活跃兄弟的份额会
  立即按权重再分配给活跃兄弟。
- 叶子在 `enabled == true` 且队列非空时活跃；内部组在启用且任一后代仍有
  待处理 I/O 时活跃。禁用内部组会暂停整个子树但不丢弃请求。
- 线性成本模型分别配置顺序/随机读写的基准开销和每页开销：
  `cost = base[class] + per_page[class] * pages`。
- I/O 入队后，调度器从根到叶逐层选择 `vtime` 最小的可运行子树。请求派遣
  时，路径上每个组按 `delta_vtime = cost / hweight_inuse` 累加自身
  `vtime`，叶子结果在 `DispatchResult::delta_vtime` 中返回。
- 每次派遣后全局虚拟时钟前进 `cost * vrate`。设备空闲或被限流时，调用方
  通过 `AdvanceIdleTime(dt)` 让全局时钟前进 `dt * vrate`。节点满足
  `vtime <= global_vtime + tolerance_vtime + 可用突发额度` 才可派遣；否则
  请求留在队列中等待。
- 单次请求或超预算派遣形成的超额虚拟时间记入节点的债务账本，最多累计到
  `max_debt_vtime`。债务在后续派遣中按
  `min(debt, repay_fraction * delta_vtime)` 折抵，并以等额额外虚拟时间降低
  债务节点的后续优先级，因此不会长期挤占低权组。
- 节点由空闲转为可运行时执行单调唤醒对齐
  `vtime = max(vtime, global_vtime - wake_alignment_slack)`，默认不授予休眠
  期间积累的服务信用。
- 读、写完成延迟分别进入独立滑动窗口，使用可配置尾分位（默认 p95）比较
  `rlat`/`wlat` 阈值。超过阈值时按 `vrate_down_factor` 下调 `vrate`；尾延迟
  低于 `headroom * target` 时按 `vrate_up_step` 渐进回升至 `vrate_max`。

## 使用

一个调度器实例对应一个设备队列；调用方负责真实 I/O 队列、完成事件和时间
推进。调度器不做内部加锁，部署到运行时时应由上层设备队列的锁或单线程事件
循环保护。

```cpp
#include "iosched/hierarchical_io_scheduler.h"

iosched::SchedulerConfig config;
config.tolerance_vtime = 150.0;
config.read_latency_target_us = 2000.0;
config.write_latency_target_us = 4000.0;

iosched::HierarchicalIoScheduler scheduler(config);
auto root = scheduler.Root();
auto tenant = scheduler.CreateGroup(root, {5000.0, {}});
auto service = scheduler.CreateGroup(tenant, {4000.0, {}});
auto leaf = scheduler.CreateGroup(service, {10000.0, {}});

scheduler.Submit(leaf, iosched::IoClass::RandomWrite, 8, /*tag=*/42);
if (auto io = scheduler.DispatchNext()) {
    // 将 io->group / io->tag 对应的请求提交给设备。
    // 处理完成后回传尾延迟样本：
    scheduler.ReportLatency(io->io_class, observed_latency_us);
}
```

常用查询接口包括 `Snapshot()`、`HWeightInUse()`、`VTime()`、`Debt()`、
`QueuedRequests()`、`GlobalVirtualTime()` 与 `Vrate()`。`DispatchNext()`
返回空表示没有工作，或当前所有可运行路径都被虚拟时间限流；后者可通过
`AdvanceIdleTime()` 推进时钟释放。

## 构建与测试

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
ctest --test-dir build --output-on-failure
```

测试在根—租户—服务—叶子的三层组树上覆盖：

- 动态启用/停用叶子和内部子树时的 `hweight_inuse` 实时重算与链路守恒；
- 所有叶子满负载时的层级权重比例，逐叶相对误差小于 2%；
- 长休眠组唤醒后的 `vtime` 单调对齐和恢复公平性；
- 突发请求形成债务、债务上限、按比例清偿以及清偿期间低权组不饥饿；
- 带 16 深度设备队列闭环模拟中的 p95 尾延迟收敛和 `vrate` 双向调节。

默认构建只依赖 C++17 标准库。
