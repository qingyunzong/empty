# FRER C++17 静态库模块（IEEE 802.1CB-2017）

面向工业交换机转发平面的可嵌入、零第三方依赖 C++17 静态库，实现时间敏感网络
（TSN）中 FRER（Frame Replication and Elimination for Reliability）的汇聚端核心逻辑：

- **R-TAG 帧头编解码与发送端序列生成**（`0xF1C1`，6 字节大端；16 位单调回绕序列号；
  多路径副本共享同一序列号标记）
- **7.4.3 序列恢复算法**：向量恢复（Vector Recovery，`RecovSeqNum` + 可配
  `HistoryLength` 滑动位图 + `TakeAny` 初始态 + `RemainingTicks` 超时重置 +
  模 2¹⁶ 有符号 `delta`）与匹配恢复（Match Recovery，仅拦截连续相同序列号）
- **7.4.4 潜伏错误检测（Latent Error Detection）**：基于
  `P*(Paths-1)-D` 平衡差值与基线 `CurBaseDifference` 的周期比较、阈值与连续周期确认、
  锁存 `SIGNAL_LATENT_ERROR` 告警及 `LatentErrorReset` 复位
- **确定性事件测试**：覆盖 `0xFFFE→0x0002` 跨回绕乱序消除、窗口边界突跳恢复、
  超时重回 `TakeAny`、单路断纤潜伏告警与复位，共 410 项断言

## 目录结构

```
CMakeLists.txt          # 构建静态库 frer、测试 frer_tests、演示 frer_demo
include/frer/
  frer.hpp              #  umbrella 头文件
  rtag.hpp              #  R-TAG 结构/编解码、SequenceGenerator、FrerTransmitter、帧插入辅助
  recovery.hpp          #  RecoveryVerdict/Result/Counters、VectorRecovery、MatchRecovery
  latent_error.hpp      #  LatentErrorConfig/Status、LatentErrorDetector
src/
  rtag.cpp              #  R-TAG 编解码、模 2^16 有符号差值、序列生成、多路径扇出
  recovery.cpp          #  向量/匹配恢复状态机（含 ShiftSequenceHistory 与超时复位）
  latent_error.cpp      #  潜伏检测周期调度、阈值判定、告警锁存与复位
tests/test_frer.cpp     #  零依赖确定性事件测试（自带微型断言框架）
examples/frer_demo.cpp  #  四个场景的可运行事件轨迹演示
```

## 构建与验证

要求 CMake ≥ 3.16 与支持 C++17 的编译器（已在 g++ 15 / CMake 4.2 验证）。

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
ctest --test-dir build --output-on-failure   # 2 个测试：frer_tests、frer_demo
./build/frer_tests                          # 直接查看完整确定性事件轨迹
./build/frer_demo                           # 四个场景的可读演示
```

也可以不使用 CMake 直接集成到已有工程：

```bash
g++ -std=c++17 -Wall -Wextra -Wpedantic -Iinclude \
    your_main.cpp src/rtag.cpp src/recovery.cpp src/latent_error.cpp -o your_app
```

验证状态：`frer_tests` 输出 `checks=410 failures=0`；CTest 2/2 通过；
`-Wall -Wextra -Wpedantic -Wshadow -Werror` 零警告；ASan+UBSan 下 410 项检查全部通过。

## 快速上手

```cpp
#include "frer/frer.hpp"

// 发送端：每条原始帧分配一个序列号，在两条物理不相交路径上生成同序号副本
frer::FrerTransmitter tx(0xFFFE);                 // 序列号从 0xFFFE 开始
auto replicas = tx.fanOut(std::vector<uint32_t>{1, 2}); // 两个 Replica，seq 均为 0xFFFE
// replicas[0].rtag == F1 C1 00 00 FF FE（6 字节大端 R-TAG）

// 汇聚端：向量恢复
frer::VectorRecoveryConfig cfg;
cfg.historyLength = 16;   // frerSeqRcvyHistoryLength 位图位数（1..1024）
cfg.resetTicks = 100;     // RemainingTicks 看门狗；0 表示禁用
frer::VectorRecovery recovery(cfg);

for (uint16_t seq : {0xFFFE, 0xFFFE, 0x0002, 0xFFFF, 0xFFFF}) {
    frer::RecoveryResult r = recovery.process(seq);
    if (r.passed()) { /* 向上转发 */ }
    // r.verdict: Passed / DuplicateDiscarded / StaleDiscarded / TaglessDiscarded
    // r.delta:   模 2^16 有符号差值；r.outOfOrder 标记窗口内迟到新帧
}

// 周期 tick（由交换机周期任务驱动；tick 单位与平台调度粒度一致）
recovery.tick();          // RemainingTicks 递减，归零自动 SequenceRecoveryReset -> TakeAny

// 潜伏错误检测：接入恢复实例的累计计数器
frer::LatentErrorConfig ledCfg;
ledCfg.paths = 2;                 // frerSeqRcvyLatentErrorPaths
ledCfg.testPeriodTicks = 10;      // frerSeqRcvyLatentErrorPeriod
ledCfg.baselinePeriodTicks = 100; // frerSeqRcvyLatentResetPeriod
ledCfg.differenceThreshold = 5;    // frerSeqRcvyLatentErrorDifference（包数裕量）
ledCfg.requiredConsecutiveTests = 3; // 连续违例确认（覆盖一个复位周期）
frer::LatentErrorDetector led(ledCfg);
led.setAlarmCallback([](const frer::LatentErrorStatus& s) { /* 上报告警 */ });

// 每个检测周期：
led.observe(recovery.counters()); // 或 led.updateCounters(Passed, Discarded)
led.tick();                      // 内部按周期运行 LatentErrorTest / 基线采样
if (led.alarmActive()) { /* SIGNAL_LATENT_ERROR 锁存 */ }
led.resetLatentError();          // LatentErrorReset：清告警、重锚基线、计数 +1
```

匹配恢复用于仅需拦截“紧邻重复”的简单部署：

```cpp
frer::MatchRecovery match;
match.process(10); // Passed（锚定）
match.process(10); // DuplicateDiscarded（连续相同）
match.process(11); // Passed，比较值更新为 11
```

## 标准算法映射

### R-TAG（802.1CB 7.3）

线格式固定 6 字节、大端：`EtherType=0xF1C1`（2B）+ `Reserved=0x0000`（2B）+
`SequenceNumber`（2B）。`frer::RTag` 提供 `encode/decode/encodeInto`；
`insertRTagAfterMacs` / `parseRTagFromEthernet` 处理 R-TAG 位于 DA+SA 之后
（偏移 12）、原 EtherType 之前的标准插入位置。R-TAG 本身不含路径字段，
多路径副本的“副本标记”即同一 `(流, 序列号)`，路径 ID 由转发平面流识别维护
（见 `frer::Replica::pathId`）。

### 向量恢复（7.4.3.4 / 7.4.3.6 / 7.4.3.3）

- 差值严格按标准伪代码计算：
  `delta = (seq - RecovSeqNum) & 0xFFFF; if (delta & 0x8000) delta -= 65536;`
  结果区间 `[-32768, 32767]`，由 `frer::signedSequenceDelta` 实现并通过边界测试。
- 位图第 `i` 位对应序列 `(RecovSeqNum - i) mod 2^16`，第 0 位即 `RecovSeqNum`。
- `TakeAny=true`（复位/初始化/超时后）：任意序列号直接锚定，清位图、置 bit0。
- `delta>0`：按标准移位循环推进窗口——`delta-1` 次 `ShiftSequenceHistory(0)`
  填入跨过的“未见”位，再 `ShiftSequenceHistory(1)` 标记本帧；移出的最老位为 0
  时累计 `lostPackets`。前向突跳（含 `delta>=HistoryLength`）同样接受并刷新窗口。
- `delta==0`：bit0 已置位 → 重复丢弃。
- `delta<0` 且 `-delta < HistoryLength`：对应位已置位判重复；否则作为窗口内乱序
  新帧接受并置位（`outOfOrderPassed`）。
- `delta<0` 且 `-delta >= HistoryLength`：超出接收区间，判陈旧丢弃（边界 `==L` 即出局）。
- `tick()` 驱动 `RemainingTicks`；归零执行超时复位（`TakeAny=true`、位图清零、
  `timeouts++`、`resets++` 并重新装定看门狗）。接受帧默认重装看门狗；
  `restartTimerOnDiscard=true` 时按 7.5 Individual Recovery 语义在丢弃帧上也重装。
- `reset()` 对应管理/BEGIN 的 `SequenceRecoveryReset`：只复位算法状态，累计计数器保留。

### 匹配恢复（7.4.3.5）

维护最后接受的序列号；与当前帧相等即重复丢弃，否则接受并更新。相等比较天然
回绕安全。注意其已知局限：若两个相同序列号副本之间插入了其他序列号，匹配算法
无法去重——该场景应使用向量恢复（测试中显式记录了此行为）。

### 潜伏错误检测（7.4.4 / 10.4.1.12）

健康的 n 路径复合流满足“每通过 1 帧，期望丢弃 n-1 个副本”。检测器维护：

- 平衡差值 `M(P,D) = P*(paths-1) - D`（`P`=通过帧累计、`D`=丢弃帧累计）；
- 基线 `CurBaseDifference`：每个 `baselinePeriodTicks`（`frerSeqRcvyLatentResetPeriod`）
  或显式 `refreshBaseline()` 采样锚定；
- 检测作业（`testPeriodTicks` = `frerSeqRcvyLatentErrorPeriod`）计算
  `deviation = |M - CurBaseDifference|`，当 `deviation > differenceThreshold`
  （严格大于，对应 `frerSeqRcvyLatentErrorDifference`）记一次违例；
- 连续 `requiredConsecutiveTests` 次违例（将其跨度配置为覆盖一个复位周期即满足
  “超过阈值且持续达复位周期”）后锁存告警并触发一次上升沿回调；
- 告警保持直到 `resetLatentError()`（`LatentErrorReset`）：清告警/违例计数、
  以当前计数器重锚基线、`latentErrorResets++`（对应 `frerCpsSeqRcvyLatentErrorResets`）。

## 确定性事件测试场景

`tests/test_frer.cpp` 中的事件脚本同时打印逐帧判定轨迹，四个规定场景均有精确
期望值与计数器断言：

| 场景 | 关键事件序列 | 验证点 |
| --- | --- | --- |
| 跨回绕乱序消除 | 锚定 `0xFFFE` → 其副本重复 → `0x0002`（delta=+4 跨回绕）→ 迟到的 `0xFFFF/0x0000/0x0001` 各先通过后副本丢弃 → `0xFFFE` 延迟副本命中滑动位 → `0xFFFD` 窗口内接受 | passed=6、duplicates=6、OOO=4、stale=0；delta 边界 ±32768 |
| 窗口边界突跳恢复 | L=4，`100..103` 填满 → 突跳 `107`（delta=4=L）位图刷新为 `[1,0,0,0]` → `106/104` 迟到接受且副本消除 → `103`（delta=-4=L）陈旧丢弃 → `112`（delta=5>L）再突跳恢复 | passed=9、duplicates=3、stale=2、OOO=3 |
| 超时重回 TakeAny | `resetTicks=3`，收帧重装 → 3 次 `tick()` 归零触发复位 → `TakeAny=true`、位图清空、`timeouts=1` → 任意序列号 `0x1234` 重新锚定；管理复位保留累计计数；`resetTicks=0` 禁用看门狗 | 状态迁移与计数全部断言 |
| 单路断纤潜伏告警 | 双路径各 20+20 帧健康（P=D=40，基线差 0）→ 切断路径 B，仅 A 路连续帧使偏差 10/15/20 → 第 3 次连续违例锁存告警（回调 1 次）→ 继续失衡不重复回调 → `resetLatentError` 清告警并重锚 → 持续故障再次 3 周期后重新告警（回调 2 次） | 告警时刻、偏差值、锁存、复位与再检测 |

另有 R-TAG 已知字节向量（`F1 C1 00 00 FF FE`）、生成器回绕、多路径副本同序号、
以太网帧插入/解析、Match 连续相同拦截与回绕、阈值严格大于边界、n=3 比例
（2 丢弃/通过）与 tick 调度周期等测试。

## 嵌入与集成说明

- 仅依赖 C++17 标准库（`<cstdint>/<vector>/<functional>/...`），无第三方依赖、
  无动态库要求；产物为静态库 `libfrer.a`，可直接链入交换机固件或守护进程。
- 所有时间均以整数 tick 表达，平台只需把周期参数映射为自身调度粒度
  （例如 1 tick = 1 ms，或将 `frerSeqRcvyResetMSec` 换算为 tick）。
- 库对象非线程安全：转发平面应在每个流/恢复实例的收包上下文串行调用
  `process()`，或由上层加锁；`LatentErrorDetector` 的计数器快照由管理/周期任务
  采样传入，可与数据面无锁交接（按平台内存模型加适当同步）。
- 计数器为纯累计 `uint64_t`，复位算法状态不清零统计，便于与 SNMP/MIB
  `frerCpsSeqRcvy*` 对象对接。
