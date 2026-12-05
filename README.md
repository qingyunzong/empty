# JIT 线性扫描寄存器分配与活跃区间分裂库

一套仅依赖 C++17 标准库的可嵌入后端组件，实现 Wimmer–Franz 风格线性扫描、
多段活跃区间、生命周期空洞复用、循环深度加权溢出、区间分裂、CFG 边解析、
并行移动解环和符号等价校验。

## 构建与测试

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Debug
cmake --build build -j
ctest --test-dir build --output-on-failure
```

库目标 `jit_linear_scan` 以静态库形式提供，公开头文件为
`include/jit/linear_scan.hpp`。CMake 目标和测试均启用：

`-Wall -Wextra -Wconversion -Werror -pedantic`

也可以直接编译测试：

```bash
g++ -std=c++17 -Wall -Wextra -Wconversion -Werror -pedantic \
  -Iinclude tests/test_linear_scan.cpp src/linear_scan.cpp \
  -o linear_scan_tests
```

## 数据流

1. 构造 `jit::Program`：`CFG`、线性化块序 `linear_order`、带使用/定义和
   clobber 信息的 `Instruction`、`RegisterFile` 与寄存器约束。
2. `jit::buildLayout()` 按线性块序分配单调坐标；`jit::buildLiveness()`
   做迭代式活跃性数据流，并为每个 VReg 生成有序 `LiveSegment` 列表、
   排序后的 `UsePosition` 列表和 `LoopSpan`。
3. `jit::LinearScanAllocator` 按区间起点扫描，维护 `unhandled`、`active`
   和 `inactive`，产出 `RangeAllocation`、`SplitRecord` 与
   `AllocationDecision`。
4. `AllocationResult::validate()` 检查区间覆盖、物理寄存器冲突、固定约束
   和 call-clobber 约束。
5. `jit::EdgeResolver` 对每条 CFG 边比较出口/入口位置，生成并行赋值序列，
   选择块尾、块首或关键边分裂块作为插入点。
6. `jit::checkEdgePlanSymbolically()` 和
   `jit::verifyEdgeResolution()` 用符号 token 执行移动序列，验证交换环、
   临时寄存器 break 和关键边位置。

## 嵌入示例

```cpp
#include "jit/linear_scan.hpp"

jit::Program program;
// 填充 program.cfg、program.instructions、program.registers。

jit::LivenessInfo liveness = jit::buildLiveness(program);
jit::LinearScanAllocator allocator(program.registers);
jit::AllocationResult allocation =
    allocator.allocate(liveness.intervals, liveness.loops);

std::vector<std::string> allocation_issues =
    allocation.validate(program.registers, liveness.intervals);

jit::EdgeResolver resolver(program.cfg, liveness.layout, liveness,
                           allocation);
jit::EdgeResolutionResult edges = resolver.resolve();
std::vector<std::string> edge_issues =
    jit::verifyEdgeResolution(edges, &program.cfg);
```

边移动求解器支持：

- 普通依赖链按安全顺序发射拷贝；
- 二元素交换环直接生成 `Move{..., swap=true}`；
- 更长的环使用调用方提供的 scratch 寄存器，或自动使用专用 stack temp；
- 对最终序列做符号并行赋值等价检查。

## 关键设计

- `LiveInterval` 可包含多个不相交 `[start, end)` 子区间；扫描器在空洞处
  将已完成前缀移入 `inactive`，并把未来段重新加入 `unhandled`，因此空洞中的
  物理寄存器可被其他区间复用。
- Spill weight 汇总使用点权重，并按循环嵌套深度乘以 `10^depth`；无使用点时
  回退为段长加权。
- 分裂候选按“后缀循环深度更低 → 位于空洞/段边界 → 位于循环出口 → 坐标更小”
  排序，记录 `position`、`loop_depth`、`in_hole` 和 `outside_loop`。
- 压力下优先抢占权重最低且可移动的 active victim；若当前区间权重更低，则
  分裂当前区间并将前缀放入栈槽。固定寄存器和 `must_reside_in_register`
  区间不会被当作可抢占 victim。
- 调用约定破坏通过 `RegisterConstraint{reg, begin, end, Clobber}` 表达；
  跨越 clobber 点的区间不会被分配到被破坏的物理寄存器，除非它是显式固定
  约束。
- 关键边定义为“前驱有多个后继且后继有多个前驱”。此时块尾和块首都不是
  边局部位置，解析器分配专用 split block 描述并校验其与原边匹配。

## 测试覆盖

`tests/test_linear_scan.cpp` 是无第三方依赖的测试二进制，覆盖：

- 300 组随机排列的并行移动符号等价，包含二交换、三循环和临时寄存器路径；
- 生命周期空洞中的同一物理寄存器复用；
- 固定物理寄存器约束触发 victim 抢占；
- 六长寿命值跨越 caller-saved clobber 调用时避让 r0–r3；
- 含外层/内层循环、16 个高压 VReg、回边和关键边的完整 CFG 流水线；
- 关键边 `0 -> 1` 的 split block、交换解环和 temp 解环集成；
- 分配与边解析的确定性重复运行；
- 1000 组随机多段区间与寄存器文件的覆盖/冲突/约束不变量；
- `AllocationResult::validate()` 与
  `verifyEdgeResolution()` 的不变量检查。
