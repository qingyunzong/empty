# tensor_sched

纯 C++17 标准库实现的可嵌入张量编译器调度与边界推导组件。它提供多阶段张量 IR、
Halide/TVM 风格调度原语、基于区间算术的反向 Bounds Inference、嵌套循环 AST 与
轻量张量解释器。

## 能力范围

- 多阶段 DAG IR：`Graph`、`Stage`、`Access`、仿射坐标表达式与用户 kernel。
- 调度变换：
  - `Schedule::split(axis, factor)`：生成 outer/inner 轴，尾块循环上界使用
    `min(factor, extent - outer * factor)`，正确处理非整除。
  - `Schedule::reorder(axes)`：严格校验全排列与轴存在性。
  - `Schedule::fuse(outer, inner)`：融合相邻循环，并通过除法/取模别名保留原坐标映射。
  - `Graph::computeAt(producer, consumer, loop_level)`：把生产者 AST 嵌入消费者指定层级。
  - `Graph::computeInline(stage)`：在消费者读取处递归内联求值，不分配中间缓冲。
- 静态边界推导：
  - 对仿射访存表达式做精确整数区间投影。
  - 枚举锚点外层循环实例，得到每个 tile 的 `[min,max]`、最小形状与逻辑偏移。
  - 生成带动态形状/偏移的 `Alloc` AST，解释器按 tile 分配精确局部缓冲。
  - 静态检查负索引、越界、错误 rank、未知轴、环依赖、无效融合层级和非法 `compute_at`。
- 执行与验证：
  - `Compiler::compile` 生成 AST 与 `BoundsReport`。
  - `Interpreter::run` 执行 AST，返回输出、分配记录和峰值存活元素数。
- `tests/test_tensor_sched.cpp` 覆盖两级 2D 模板卷积、步长 2、非整除分块、
  `compute_at` level 0..4、多层 `compute_at` 链、`compute_inline`、
  fuse/tail 与非法调度。

## 目录

- `include/tensor_sched/tensor_sched.hpp`：header-only 核心库。
- `tests/test_tensor_sched.cpp`：完整断言测试与卷积验证场景。
- `examples/two_level_conv_demo.cpp`：两级卷积分块融合演示。
- `CMakeLists.txt`：接口库、测试和演示目标。

## 构建与测试

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
ctest --test-dir build --output-on-failure
./build/two_level_conv_demo
```

也可以直接编译测试：

```bash
g++ -std=c++17 -Wall -Wextra -Wpedantic -Iinclude \
  tests/test_tensor_sched.cpp -o tensor_sched_tests
./tensor_sched_tests
```

## 编程模型

`loop_level` 表示锚点之外的消费者循环轴数量：`0` 位于消费者最外层循环之前，
`axes.size()` 位于消费者最内层计算之前。例如消费者调度顺序为
`[y.outer, x.outer, y.inner, x.inner]` 时，`computeAt("conv1", "conv2", 2)`
表示在 `y.outer` 与 `x.outer` 之内、`y.inner` 与 `x.inner` 之前放置 `conv1`。

```cpp
tsched::Graph graph;

tsched::TensorData input;
input.id = "input";
input.shape = {12, 16};
input.data.resize(12 * 16);
// 填充输入...
graph.addInput(input);

tsched::Stage conv1;
conv1.id = "conv1";
conv1.dimensionNames = {"y", "x"};
conv1.extent = {10, 14};
// 添加 3x3 滑窗 Access，并设置 conv1.kernel ...
graph.addStage(std::move(conv1));

tsched::Stage conv2;
conv2.id = "conv2";
conv2.dimensionNames = {"y", "x"};
conv2.extent = {4, 6};
// conv2 以 stride 2 读取 conv1 的 3x3 窗口 ...
graph.addStage(std::move(conv2));
graph.setOutput("conv2");

graph.stage("conv2").schedule.split("y", 3);
graph.stage("conv2").schedule.split("x", 4);
graph.stage("conv2").schedule.reorder(
    {"y.outer", "x.outer", "y.inner", "x.inner"});
graph.computeAt("conv1", "conv2", 2);

tsched::Program program = tsched::Compiler::compile(graph);
tsched::ExecutionResult result = tsched::Interpreter{}.run(program, graph);
const std::vector<double>& output = result.outputs.at("conv2");
```

边界报告可在执行前检查：

```cpp
const tsched::PlacementBounds& bounds =
    program.bounds.require("conv1", "conv2", 2);
for (const tsched::BoundsSlice& tile : bounds.slices) {
    // tile.shape 是该锚点下生产者的最小局部尺寸；
    // tile.offset 是逻辑坐标到局部缓冲坐标的重映射偏移。
}
```

## 已验证的最小边界

演示场景中，`conv1` 是 `10x14` 的一级 3x3 stride-1 卷积；`conv2` 是 `4x6` 的
二级 3x3 stride-2 卷积。对 `conv2` 执行 `split(y,3)`、`split(x,4)` 并重排为
outer-tile 优先后，`conv1` 在 level 2 的四个锚点切片为：

| `(y.outer, x.outer)` | 最小局部形状 | 逻辑偏移 | 反向区间 |
|---|---:|---:|---|
| `(0,0)` | `[7,9]` | `[0,0]` | y `[0,6]`, x `[0,8]` |
| `(0,1)` | `[7,5]` | `[0,8]` | y `[0,6]`, x `[8,12]` |
| `(1,0)` | `[3,9]` | `[6,0]` | y `[6,8]`, x `[0,8]` |
| `(1,1)` | `[3,5]` | `[6,8]` | y `[6,8]`, x `[8,12]` |

实际分配记录与上表逐元素一致；调度输出、未调度 IR 输出和独立朴素参考实现的
最大绝对误差均为 `0`。额外的三级阶段嵌套 `compute_at` 链测试还验证了
`conv2` 的四个 tile 缓冲 `[3,4]`、`[3,2]`、`[1,4]`、`[1,2]`，以及每个
`conv2` tile 内重复出现的 `conv1` 精确边界。

## 实现说明

库是 header-only、C++17、仅使用标准库。`Compiler` 先做图与静态边界校验，
再执行区间推导并 lowering 为 `Stmt` AST；`Interpreter` 维护循环词法变量作用域、
输入张量、局部 `Buffer`、分配轨迹与峰值存活量。Kernel 以回调形式提供，
因此组件不绑定具体卷积算法，但 `Access` 必须完整声明 kernel 的仿射访存，
以保证边界推导与实际读取严格一致。
