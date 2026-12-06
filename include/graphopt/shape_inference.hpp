#pragma once

#include "graphopt/graph.hpp"

namespace graphopt {

class ShapeInference {
public:
    // Infers and stores dtype/shape for every node in topological order.
    // Symbolic dimensions are preserved. A dimension conflict is an error.
    static void infer(Graph& graph);

    // Strict NumPy/ONNX bidirectional broadcasting. Symbol != constant (except
    // 1) and two different symbols are rejected because their runtime equality
    // cannot be proven statically.
    static Shape broadcast_shape(const Shape& lhs, const Shape& rhs);

    static Shape conv2d_output_shape(const Shape& input_shape,
                                     const Shape& weight_shape,
                                     const Conv2DAttrs& attrs);

    static Shape matmul_shape(const Shape& lhs, const Shape& rhs);

    static Shape transpose_shape(const Shape& input_shape,
                                 const std::vector<std::int64_t>& perm);
};

}  // namespace graphopt
