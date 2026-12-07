# alerteng — 纯 C++17 告警评估与路由抑制核心

无第三方依赖的嵌入式告警引擎，围绕确定性虚拟时钟（毫秒时间戳由调用方注入）
构建，适合周期评估上万条规则并将活跃事件分发到值班通道的监控服务。

## 构建与测试

```sh
cmake -S . -B build
cmake --build build -j
ctest --test-dir build --output-on-failure
```

产物为静态库 `libalerteng.a` 与测试可执行文件 `alerteng_tests`。编译开启
`-Wall -Wextra -Wpedantic`，不依赖任何第三方库。

## 模块划分

- `include/alerteng/alert_engine.hpp`：公共类型与 `Engine` 接口。
- `src/labels.cpp`：规范化标签指纹（FNV-1a，长度前缀防注入，与插入顺序无关）。
- `src/nfa.hpp` / `src/nfa.cpp`：Thompson NFA 正则，epsilon 闭包子集模拟，
  匹配耗时对输入长度线性、无回溯。
- `src/matchers.cpp`：等值、不等值、前缀、非前缀、正则、非正则六类匹配器。
- `src/routing.cpp`：深度优先路由树，解析 `continue` 续配分支与兜底接收组。
- `src/engine.cpp`：四态状态机、缺口/陈旧判定、静默与抑制、通知分发。
- `tests/`：33 个确定性时序用例，覆盖全部要求的边界语义。

## 四态持久状态机

按指标标签集指纹为每条规则维护独立的 `Inactive / Pending / Firing /
KeepFiring` 状态：

- 条件连续成立满 `for_duration` 后由 `Pending` 晋升 `Firing`；`for` 为 0
  时立即 `Firing`。条件在满足前中断则回到 `Inactive` 并重新计时。
- `Firing` 在条件失效或序列失联时转入 `KeepFiring`，倒计时
  `keep_firing_for`；倒计时结束前条件再度成立则立即回到 `Firing`，
  保留 `active_since` / `fired_at`，不重新走 `for`。
- 倒计时到期才回到 `Inactive`，此后再次触发需重新跑完整 `for`。

## 缺口容忍与陈旧标记

- 显式 `StaleNaN`（`Sample::stale`）在评估时刻立即终止序列，即使仍处于
  `staleness_delta` 内；新的有效样本到达即复活。
- 未超出 `staleness_delta` 的短缺口沿用最近有效样本（边界 `now - ts ==
  staleness_delta` 视为仍有效）。
- 超出 `staleness_delta` 的超时缺失按序列不存在处理。

## 路由、静默与抑制

- 路由树深度优先：首个匹配的非 `continue` 子节点胜出并停止兄弟评估；
  `continue` 节点在子树接收组之外额外向自身接收组分发；无任何子节点命中时
  使用继承的兜底接收组；同名接收组去重。
- 静默规则按左闭右开窗口 `[starts_at, ends_at)` 精确生效。
- 抑制规则要求源告警处于活跃态（`Firing` 或 `KeepFiring`）、源/目标匹配器
  分别命中，且 `equal` 指定标签键值完全一致；某 `equal` 键在源与目标上同时
  缺失时按相等处理，仅一侧缺失则不相等。指纹相同的告警严格禁止自我抑制。

## 最小用法

```cpp
AlertRule rule;
rule.name = "HighCpu";
rule.op = CmpOp::Gt;
rule.threshold = 80.0;
rule.for_duration = 60'000;
rule.keep_firing_for = 300'000;
rule.staleness_delta = 5'000;

EngineConfig config;
config.rules.push_back(rule);
config.route_tree.receiver = "oncall";
Engine engine(std::move(config));

engine.evaluate(now, samples);          // 注入虚拟时钟与本周期样本
for (const Alert& a : engine.alerts()) { /* 四态快照 */ }
for (const Notification& n : engine.notifications()) { /* 分发结果 */ }
```
