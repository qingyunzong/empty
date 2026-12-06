# Reduction Scheduler

一个仅依赖 C++17 标准库的可嵌入 Actor 归约抢占调度器。它提供：

- 每核四级优先级运行队列：`MAX`、`HIGH`、`NORMAL`、`LOW`
- 默认每个时间片 4000 reductions 的确定性抢占预算
- `NORMAL:LOW = 8:1` 的权重轮转，持续满载时 `LOW` 仍能获得约 `1/9` 的服务份额
- 邮箱等待/精准唤醒，不会丢失唤醒信号
- 多工作线程本地调度、最高负载邻居工作窃取、周期性迁移平衡
- 进程等待延迟、归约消耗、核心利用率、窃取成功次数等实时统计

## 调度语义

### 归约预算

每个 Actor 回调代表一个可抢占的时间片。Actor 必须在可归约边界调用
`ActorContext::consume()`：

```cpp
while (context.consume()) {
    // 一次函数调用、发送、邮箱操作或其他可归约工作
}
```

当预算耗尽、或存在更高优先级的 `MAX` 进程等待时，`consume()` 返回
`false`，回调应尽快返回。调度器随后把进程放回本级队尾。`MAX` 抢占通过
`max_runnable` 检测实现，因此正在运行的低优先级 Actor 会在下一个归约边界
让出。

该库不能在任意机器指令处强行中断用户代码。长时间阻塞系统调用、无
`consume()` 的纯计算循环不属于可抢占区域；这是协作式归约点模型与 BEAM
可归约函数模型的共同约束。

### 优先级与权重

每个核心独立维护四个队列。选择顺序如下：

1. `MAX`：严格优先；等待中的 `MAX` 会触发低优先级 Actor 的归约边界抢占。
2. `HIGH`：严格优先于 `NORMAL` 和 `LOW`。
3. `NORMAL` 与 `LOW`：按 `SchedulerConfig::normal_weight` 与
   `low_weight` 的配额轮转。默认每轮先服务 8 次 `NORMAL`，再服务 1 次
   `LOW`。即使 `NORMAL` 队列始终满载，`LOW` 也不会饿死。

### 等待与唤醒

Actor 在邮箱为空且无法继续工作时调用 `suspend()`。回调返回后，调度器在
邮箱锁内完成 `RUNNING -> WAITING` 转换和空邮箱检查。发送方在同一个邮箱锁
内完成入队；若目标处于 `WAITING`，则立即转为 `RUNNABLE` 并按亲和性重新
入队。因而不存在“检查为空后、进入等待前”的丢唤醒窗口。

## 工作窃取与迁移

工作线程只在本地四级队列均为空时窃取。窃取协议：

- 读取所有其他核心的近似负载，按负载从高到低选择受害者。
- 仅尝试锁定一个受害者队列，绝不嵌套持有两个核心队列锁。
- 只移除状态为 `RUNNABLE`、未被硬亲和到其他核心、未设置
  `non_migratable` 的进程。
- 每个受害者队列按 `MAX`、`HIGH`、`NORMAL`、`LOW` 固定顺序尝试。
- 被窃取进程带冷却计数；重新入队时递减，冷却结束前不能被再次窃取。
- 窃取者取得进程后立即执行，不会被标记为 `RUNNING` 后遗忘。

周期性迁移平衡由工作线程按 `migration_interval` 触发：计算全局负载最大值
和最小值；当差值超过 `migration_threshold` 时，将一个可迁移进程从最高负
载核心移动到最低负载核心。也可以调用 `Scheduler::balance_once()` 强制执行
一次平衡。

## 快速使用

```cpp
#include "reduction_scheduler/scheduler.hpp"

#include <chrono>
#include <memory>

using namespace reduction_scheduler;

int main() {
    SchedulerConfig config;
    config.worker_count = 4;
    config.reduction_budget = 4000;
    Scheduler scheduler(config);

    ActorOptions responder_options;
    responder_options.priority = Priority::HIGH;
    ActorId responder = scheduler.spawn(
        responder_options, [](ActorContext &context) {
            Message message;
            if (!context.try_receive(message)) {
                context.suspend();
                return;
            }
            const auto value =
                std::static_pointer_cast<int>(message);
            if (*value < 0) {
                context.finish();
            }
        });

    auto remaining_slices = std::make_shared<int>(100);
    ActorId cpu = scheduler.spawn(
        [remaining_slices](ActorContext &context) {
            if (--*remaining_slices <= 0) {
                context.finish();
                return;
            }
            while (context.consume()) {
                // 长计算 Actor 的可归约工作块
            }
        });

    scheduler.send(responder, std::make_shared<int>(42));
    scheduler.send(responder, std::make_shared<int>(-1));

    scheduler.wait_for_completion(
        std::chrono::milliseconds(1000));
    scheduler.stop();
    return 0;
}
```

CPU Actor 如需退出，应在自己的业务条件满足时调用 `context.finish()`。
仅从回调 `return` 表示“本时间片主动让出”，进程会重新入队。

## 主要 API

```cpp
ActorId spawn(ActorOptions options, ActorFunction actor);
ActorId spawn_on(CoreId core, ActorOptions options, ActorFunction actor);
bool send(ActorId target, Message message);

SchedulerStats stats() const;
std::optional<ProcessStats> process_stats(ActorId id) const;
bool balance_once();

bool wait_for_idle(std::chrono::milliseconds timeout);
bool wait_for_completion(std::chrono::milliseconds timeout);
```

`process_stats(id)` 提供：

- 累计 reductions 与时间片次数
- 邮箱收发计数
- 等待次数、累计等待时间、最大等待时间和当前等待时间
- 迁移与窃取次数
- 最后执行核心和进程状态

`SchedulerStats` 提供全局与逐核统计：

- 可运行、运行中、等待中和存活进程数
- 时间片、reductions、消息总数
- 窃取尝试/成功次数
- 迁移进入/迁出次数
- 忙碌时间与核心利用率 `busy_nanoseconds / core_elapsed_nanoseconds`

## 构建与测试

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
ctest --test-dir build --output-on-failure
```

库和测试均使用：

```text
-Wall -Wextra -Wconversion -Werror
```

测试覆盖：

- 长计算 `NORMAL` Actor 与海量短消息 `HIGH` Actor 混跑，消息全部完成且
  延迟满足上界。
- 同等 `NORMAL` 优先级下，长计算 Actor 仍通过归约让出，短消息 Actor
  不被饿死。
- `NORMAL` 满载时 `LOW` 的调度份额约为 `1/9`。
- `MAX` 进程在低优先级 Actor 的下一个归约边界触发抢占。
- 邮箱挂起、并发发送和精准唤醒，以及等待延迟统计。
- 单核一次灌入 10000 个 Actor，通过工作窃取在多个核心完成，零丢失。
- 非迁移标志、硬亲和、窃取统计、显式迁移平衡和核心利用率。

## 嵌入方式

```cmake
add_subdirectory(path/to/reduction_scheduler)
target_link_libraries(your_target
    PRIVATE reduction_scheduler::reduction_scheduler)
```

公共头文件只依赖标准库。`Message` 是 `std::shared_ptr<void>`，调用方可用任
意 `std::shared_ptr<T>` 作为消息载荷。

## 生命周期说明

- 调度器构造时自动启动工作线程；`start()` 可重复调用。
- `stop()` 通知工作线程退出并等待当前时间片结束，不会强制杀死正在执行的
  用户回调。
- 应在停止前调用 `wait_for_completion()` 完成业务排空。`stop()` 时仍处于
  `RUNNABLE` 或 `WAITING` 的 Actor 不会自动被执行。
- 已退出进程的轻量统计记录保留到调度器析构，以便查询最后一次运行的指标。
