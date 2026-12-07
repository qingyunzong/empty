# Tomita GLR + SPPF 解析引擎

零第三方依赖、纯 C++17、可嵌入的 Tomita 广义 LR（Generalized LR）解析器与
共享打包解析森林（SPPF）构造库。仅依赖 C++ 标准库，全部以头文件形式提供。

## 目录结构

- `include/glr/grammar.hpp`：上下文无关文法，显式终结符/非终结符、ε 产生式、规则优先级。
- `include/glr/first_follow.hpp`：定点迭代计算 `FIRST`/`FOLLOW`（用位集表示，ε 占独立位）。
- `include/glr/lr.hpp`：LR(0) 项目集规范族、DFA 与 `LR(0)` / `SLR(1)` 分析表；冲突单元格保留全部移进/归约动作，只统计不报错。
- `include/glr/sppf.hpp`：SPPF 节点按 `(kind, symbol, left, right)` 去重，同一跨度的多种推导打包为 Packed Node。
- `include/glr/glr.hpp` 与 `glr_runtime.inl`：分层 GSS、工作队列归约、ε 环守卫、收敛后统一移进的 Tomita 运行期。
- `include/glr/enumerate.hpp`：无重复枚举全部派生树、记忆化派生计数、按规则优先级消歧。
- `include/glr/glr_all.hpp`：一次性引入全部组件的总入口。
- `tests/`：自带轻量断言框架的单元测试。

## 核心算法

### 分析表

1. 增广文法加入 `S' -> S` 与结束符 `__end__`，并在 `FOLLOW` 定点迭代开始前把结束符播种到原起始符，保证沿产生式正确传播。
2. 工作队列闭包加 `goto` 构造 LR(0) 规范族；SLR(1) 仅在 `FOLLOW(lhs)` 内放置归约动作，LR(0) 在所有终结符上放置。
3. 同一单元格可同时含多个 Shift/Reduce/Accept 动作，分别统计移进-归约与归约-归约冲突数量，但绝不丢弃任何动作。

### GSS 运行期

- GSS 节点以全局 `(LR 状态, 输入位置)` 标识；多条归约到达同层同状态时合并为同一节点，避免栈组合指数爆炸。
- GSS 边以 `(from, to, symbol, sppf_node)` 标识，区分同端点同符号但不同 SPPF 跨度的边。
- 每个输入位置先跑归约子阶段：工作队列处理当前层全部活跃节点，对每条可触发规则枚举所有长度恰为 `|rhs|` 的 GSS 路径，路径终点即归约基栈，按 `goto` 生成同层新节点/边并入队；仅新节点或新边才触发重入队，从而拦截 ε 自环导致的无限归约，并设安全上限兜底。
- 归约子阶段收敛（队列清空）后，统一对当前层执行移进，生成下一层活跃栈顶；下一层为空即判定输入拒绝。

### SPPF 与枚举

- 终结符、ε、非终结符分别 intern；非终结符以 `(symbol, left, right)` 唯一标识，多次推导追加为不同 Packed Node 并去重。
- `SppfEnumerator` 提供记忆化派生计数、无重复完整树枚举（递归笛卡尔积展开 Packed Node），以及按每条规则优先级逐节点选优的消歧枚举。
- 含环 SPPF（如 nullable 左递归的自引用）在有限枚举/计数时抛出明确异常，而非栈溢出。

## 快速上手

```cpp
#include "glr/glr_all.hpp"
using namespace glr;

Grammar g;
int E = g.add_nonterminal("E");
int plus = g.add_terminal("+"), num = g.add_terminal("n");
g.add_rule(E, {E, plus, E});
g.add_rule(E, {num});

GlrParser parser(g, E);  // 默认 SLR(1)
ParseResult result = parser.parse({Token(num), Token(plus), Token(num)});

SppfEnumerator enumerator(parser.forest());
std::uint64_t trees = enumerator.count_derivations(result.root);
std::vector<ParseTree> all = enumerator.enumerate_all(result.root);
```

构造时可传 `TableKind::Lr0` 或 `TableKind::Slr1`；也可直接把已构建的
`LrTable` 交给 `GlrParser`。用 `Grammar::set_rule_priority` 提升某条产生式后，
调用 `enumerate_with_priority` 或 `count_derivations_with_priority` 消歧。

## 构建与测试

```bash
cmake -S . -B build
cmake --build build
ctest --test-dir build --output-on-failure
```

测试覆盖：FIRST/FOLLOW（含 nullable）、SLR 冲突保留、算术歧义文法的卡特兰数
派生计数与无重复枚举、悬空 else 双派生及优先级消歧、左/右递归、ε 归约-归约
冲突、nullable 左递归终止性、非法输入拒绝、LR(0) 与 SLR(1) 表差异下的 GLR
接受，以及 SPPF/GSS 共享压缩。
