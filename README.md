# graphopt

一个可嵌入的 C++17 计算图优化与等价校验库。实现仅依赖 C++ 标准库，默认以
`-Wall -Wextra -Wconversion -Werror` 编译。

## 功能

- DAG 校验：检查缺失输入、非法输出、重复输出名和有向环，并返回确定性拓扑序。
- 静态类型/形状推导：
  - `Dim` 支持常量维、符号维（例如 `Dim::symbolic("N")`）和 Reshape 专用 `-1`。
  - `Add`/`Mul` 使用严格的 NumPy/ONNX 双向广播规则。
  - `Conv2D` 按 `floor((input + pad_begin + pad_end -
    dilation * (kernel - 1) - 1) / stride) + 1` 推导 NCHW 输出尺寸。
  - 支持批量 `MatMul`、带 `-1`/`0` 语义的 `Reshape`、`Transpose`、`Concat`。
  - 维度冲突、无法静态证明的符号广播、非法轴/置换、类型不一致均抛
    `graphopt::GraphError`。
- 迭代常量折叠与 DCE：
  - 所有输入均为常量时，用参考求值器执行真实数值计算并原位替换为 Constant。
  - 从图输出反向可达性分析，删除悬空节点和无用常量。
- 等价融合：
  - `Conv2D + BatchNorm` 吸收为新的卷积权重/偏置，要求四个 BN 参数和卷积权重均为
    常量，且 Conv 输出只被 BN 消费一次、不是图输出。
  - `MatMul + Add -> Gemm`，随后 `Gemm + Relu/Sigmoid/Tanh -> FusedGemm`。
  - 连续 Reshape 合并或抵消；连续 Transpose 合成，逆置换时直接抵消。
  - 所有图输出使用“外部输出名 + 源节点”别名，融合删除中间节点时输出名保持稳定。
- 参考数值求值器：支持上述全部算子以及 `Identity`，可用于融合前后逐元素等价校验。

## 构建与测试

```bash
cmake -S . -B build -DBUILD_TESTING=ON
cmake --build build -j
ctest --test-dir build --output-on-failure
```

测试覆盖：

- 符号 batch 广播、Conv2D 公式、MatMul/Reshape/Transpose/Concat。
- 环路、广播冲突、类型冲突和非法 Reshape。
- 常量链级联折叠、DCE 和悬空分支清理。
- Conv2D + BatchNorm 权重公式、数值等价及共享 Conv 输出防误融合。
- MatMul + Add + Activation 融合与随机输入数值等价。
- Reshape/Transpose 抵消与数值等价。

## 快速使用

```cpp
#include "graphopt/evaluator.hpp"
#include "graphopt/optimizer.hpp"
#include "graphopt/shape_inference.hpp"

graphopt::Graph graph;
auto input = graph.add_input(
    "x", graphopt::DType::Float32,
    {graphopt::Dim::symbolic("N"), graphopt::Dim::constant(3)});
graphopt::Tensor bias_tensor;
bias_tensor.dtype = graphopt::DType::Float32;
bias_tensor.shape = {graphopt::Dim::constant(3)};
bias_tensor.data = {1.0, 2.0, 3.0};
auto bias = graph.add_constant("bias", bias_tensor);
auto add = graph.add_node(graphopt::OpType::Add, "add", {input, bias});
graph.add_output("y", add);

graphopt::ShapeInference::infer(graph);
graphopt::Optimizer::optimize(graph);

graphopt::InputBindings inputs;
inputs[input] = /* Tensor with concrete [runtime_N, 3] shape */;
auto outputs = graphopt::Evaluator::run(graph, inputs);
auto y = outputs.at("y");
```

## 符号维度说明

静态推导使用“常量或单一符号”的维度模型。广播时，符号相同或一侧为常量 `1` 才可
证明兼容；符号与其它常量、不同符号之间会严格报错。Conv2D 的 batch 符号可以直通
输出；空间维仅在输出表达式仍等于原符号时直通（例如 `kernel=1, stride=1,
padding=0`）。Reshape 的元素总数使用符号乘积因子规范化校验：例如
`[N, 12] -> [N, 3, 4]` 合法；`-1` 仅当结果可表示为常量或单一符号时自动填入。

数值求值时，Reshape 目标中的符号会从对应输入张量的静态符号形状和运行时具体形状
绑定；因此动态 batch 的 `[N, 12] -> [N, 3, 4]` 可直接执行。
