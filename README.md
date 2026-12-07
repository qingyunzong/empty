# adcore — 纯标准库 C++17 嵌入式反向模式自动微分内核

面向科学计算与物理仿真长时步演化的轻量 AD 内核。仅依赖 C++17 标准库，
头文件即用（header-only INTERFACE 库），提供：

- 动态计算图 `Tape`：记录加减乘除、幂、指数、对数、三角、双曲正切与
  分段线性激活（ReLU / LeakyReLU / 自定义折点 PWL）及其父依赖；前向值在
  录制时即时求值，节点 id 即拓扑序。
- 反向传播前的**双向拓扑剪枝**：给定标量输出 `y` 与待求导输入集合 `X`，
  有效子图 = `Anc(y) ∩ Desc(X)`；死分支与无关节点不接收伴随传播（零伴随）。
- **Griewank–Walther `Revolve` 二项式最优检查点调度**：`L` 步长链、槽位
  上限 `S`（`1 <= S < L`），运行期同时驻留的完整状态副本峰值严格 `<= S`；
  反向阶段按二项式步长从最近检查点重算子区间（segment Tape + 反向），
  梯度与全 Tape 反向逐位一致，重算步数受二项式最优界约束。
- **Tape-of-Tape 双重反向（HVP）**：把一阶伴随运算录制成第二张可微子图，
  精确计算 `Hv = grad(grad(f,x)·v, x)`，对照解析海森矩阵误差 ~`1e-15`、
  对照中心有限差分 ~`1e-11`。
- 完整 CTest 套件（含死分支、长序列槽位校验、非线性耦合函数、FD 与解析
  海森对照，阈值 `1e-6`）与演示程序。

## 构建与测试

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
ctest --test-dir build --output-on-failure
./build/adcore_demo
```

无需任何第三方依赖；支持 g++/clang++（C++17）。测试可单独运行：
`./build/test_tape`、`./build/test_prune`、`./build/test_hvp`、
`./build/test_revolve`。

## 目录结构

```
include/adcore/tape.hpp      # Var/Tape/算子/剪枝/通用反向 pass/Tape-of-Tape HVP/后端
include/adcore/revolve.hpp   # Revolve 二项式调度、Action 流、CheckpointedChain 驱动、理论界
tests/test_util.hpp          # 极简断言框架
tests/fd.hpp                 # 中心差分梯度 / HVP / 稠密 Hessian
tests/test_tape.cpp          # 全部算子 + 解析导数 + 中心 FD
tests/test_prune.cpp         # 双向剪枝、死分支、无关节点零伴随
tests/test_hvp.cpp           # HVP vs 解析 Hessian-vector / 中心 FD / 剪枝集成
tests/test_revolve.cpp       # (L,S) 网格、峰值槽位、重算界、与全 Tape 梯度一致性
examples/demo.cpp            # 端到端演示
CMakeLists.txt
```

## 基本用法

### 1. 建图与一阶反向

```cpp
#include "adcore/tape.hpp"
using namespace adcore;

Tape tape;
Var x = tape.input(0.7);
Var y = sin(x) * exp(x) + x * x + relu(x - 0.2);  // 运算符语法
tape.reverse(y);                                  // 全图反向，seed y=1
double gx = tape.grad(x);                          // dy/dx
```

也可显式调用 `tape.add/sub/mul/div/pow/exp/log/sin/cos/tan/tanh/pwl/relu`，
或使用 `Var` 的混合运算符（`x + 1.0`、`5.0 * x`、`pow(x, 2.5)` 等）。

### 2. 双向拓扑剪枝

```cpp
std::vector<Var> X = {x};
auto report = tape.prune(y, X);          // report.keep[i] = Anc(y)[i] && Desc(X)[i]
tape.reverse(y, &report.keep);           // 仅有效子图传播伴随
double gx = tape.grad(x);               // 与全图反向的 X 梯度一致
// 被剪枝节点（死分支 / 与 X 无关的祖先）的 adj 保持 0
```

`prune` 同时返回 `total/kept/ancestorsOfOutput/descendantsOfX` 统计。

### 3. Tape-of-Tape 海森-向量积

```cpp
std::vector<double> v = {1.0, 0.5};
std::vector<double> hv = tape.hvp(y, {x0, x1}, v);  // H v
// 可选传入与剪枝一致的 mask：tape.hvp(y, X, v, &mask)
```

内部将原 Tape 的前向图镜像到 `t2`，再用 `TapeBackend` 把一阶伴随递推
（含每个算子的局部导数系数）录制为 `t2` 上的可微子图；对标量
`q = Σ_j adj(X_j)·v_j` 再做一次普通反向，即得 `Hv`。

### 4. Revolve 二项式检查点长链

链步与终止函数用**同一个泛型仿射体**描述（分别以 `DoubleBackend` 与
`TapeBackend` 实例化），因此纯双精度前向/重算与 Tape 录制共用一份物理定义：

```cpp
struct ChainStep {
    template <class B>
    std::vector<typename B::S> operator()(const B& bk, int step,
                                          const std::vector<typename B::S>& s) const {
        using S = typename B::S;
        S x = s[0], z = s[1];
        S nx = bk.tanh(bk.add(bk.mul(bk.constant(0.35), x),
                               bk.mul(bk.constant(0.25), bk.sin(z))));
        S nz = bk.tanh(bk.add(bk.mul(bk.constant(0.30), z),
                               bk.mul(bk.constant(0.20), bk.sin(x))));
        return {nx, nz};
    }
};
struct ChainTerminal { /* 标量 y = g(s_L)，同样泛型 */ };

int L = 40, S = 3;
RevolvePlan plan = RevolveScheduler(L, S).build();         // 重算最优 DP 计划
// 或 RevolveScheduler(L, S).buildBinomial();               // 经典 Pascal 二项式步长计划
std::vector<double> x0 = {0.6, -0.4};
auto res = runCheckpointedChain(plan, x0, ChainStep{}, ChainTerminal{});
std::vector<double> ref = fullTapeChainGradient(L, x0, ChainStep{}, ChainTerminal{});
// res.gradInitial == ref ；res.peakSlots <= S ；
// res.recomputeSteps 为实际重算步数，res.overheadBound 为 Revolve 理论界
```

调度动作流采用 RevolveF9X / Alg. 799 的经典动作语义：
`Store`（快照完整状态到槽位）、`Release`（回收槽位）、`Restore`、
`Forward [a,b)`（纯双精度推进）、`UTurn [a,b)`（从 `a` 的检查点重算并录制
段 Tape，以 `b` 处伴随为种子反向，产出 `a` 处伴随）。驱动内置槽位表，
每次 `Store` 复制完整状态向量并统计并发驻留峰值。

## 二项式调度与最优界

- 二项式容量 `β(S,r) = C(S+r,S)`，取最小 `r` 使 `β(S,r) >= L`
  （`binomialCapacity`）。
- `RevolveScheduler::build()` 求解二项式检查点递归的 memoized DP：
  `C(n,q) = min_k [ k + C(n-k,q-1) + C(k,q) ]`（基例 `C(n,0)=n`），
  得到该段-Tape 执行模型下重算步数的理论最优值；测试用独立 DP 复算并要求
  实际 `recomputeSteps == DP 最优值`。
- `buildBinomial()` 按 Pascal 分解
  `C(q+r,q) = C(q-1+r,q-1) + C(q+r-1,q)` 生成经典二项式扇区步长
  （UTurn 段长为 successive binomial coefficients，如
  `L=20,S=4 -> [4,3,2,1,3,2,1,...]`），用嵌套重算把每个段 Tape 限制在
  短扇区内。
- `revolveOverheadBound(L,S)` 逐行对应 RevolveF9X `forwdCount` /
  `rvfactor` 的经典理论开销公式：
  `r = min{r : C(S+r,S) >= L}, R = C(S+r,S),`
  `bound = r·L - R·r/(S+1)`。测试要求嵌套重建开销
  `rebuildForwardSteps <= bound`，总反向重算 `recomputeSteps <= L + bound`。

## 验证结果（本仓库实测）

- `ctest`：4 个测试可执行文件全部通过（`test_revolve` 内含约 5 万条断言，
  覆盖 `S=1..6, L=S+1..80` 的动作轨迹/槽位/界网格与 `L=160,S=3` 长链压力）。
- 一阶梯度对照中心差分：最大误差约 `5e-11`（阈值 `1e-6`）。
- HVP 对照解析 Hessian-vector：最大误差 `4.4e-16`；对照中心差分 HVP：
  `3.7e-11`；稠密 Hessian 列对照中心二阶差分：`6.7e-9`。
- 检查点链梯度对照全 Tape 反向：在全部网格与长链上最大绝对差 `0.0`
  （相同算子顺序与累加结构）；对照中心差分约 `1e-11`。
- 槽位峰值：所有配置 `peakSlots == S`（`S < L` 且链足够长时槽位被占满），
  且任何网格上 `peakSlots <= S`。
- 剪枝测试显式断言：死分支节点与被排除输入（如 `z`、参数 `p`）在剪枝反向后
  伴随为 `0`，而其全图反向伴随非零；`X` 的梯度与全图/解析/FD 一致。

## 设计说明

- 通用反向 pass 是一个模板：同一套拓扑遍历与局部导数公式分别用
  `DoubleBackend`（一阶 `double` 伴随）与 `TapeBackend`（二阶时把伴随运算
  录制到第二张 Tape）实例化，保证一阶与二阶链路口径一致。
- 除法/幂/对数/三角等导数均在正向存储值上解析求值；PWL 的局部导数取前向点
  所在线段斜率（在折点外与解析子梯度一致，测试点均避开折点）。
- 每个 UTurn 使用独立段 Tape 并在反向后销毁，任一时刻只保留一个段图；
  检查点只保存完整 `vector<double>` 状态副本，不保存历史 Tape。
