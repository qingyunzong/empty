#include <cmath>
#include <cstddef>
#include <initializer_list>
#include <iostream>
#include <random>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "graphopt/evaluator.hpp"
#include "graphopt/optimizer.hpp"
#include "graphopt/shape_inference.hpp"

namespace {

using graphopt::Activation;
using graphopt::Conv2DAttrs;
using graphopt::DType;
using graphopt::Dim;
using graphopt::Graph;
using graphopt::GraphError;
using graphopt::Node;
using graphopt::NodeId;
using graphopt::OpType;
using graphopt::Shape;
using graphopt::Tensor;

void check(bool condition, const std::string& message) {
    if (!condition) {
        throw std::runtime_error("check failed: " + message);
    }
}

Shape cshape(std::initializer_list<std::int64_t> dimensions) {
    Shape shape;
    shape.reserve(dimensions.size());
    for (std::int64_t dimension : dimensions) {
        shape.push_back(Dim::constant(dimension));
    }
    return shape;
}

Tensor make_tensor(DType dtype, const Shape& shape,
                   std::vector<double> data) {
    Tensor tensor;
    tensor.dtype = dtype;
    tensor.shape = shape;
    tensor.data = std::move(data);
    return tensor;
}

NodeId add_constant(Graph& graph, const std::string& name, DType dtype,
                    const Shape& shape, std::vector<double> data) {
    return graph.add_constant(name, make_tensor(dtype, shape, std::move(data)));
}

Tensor random_tensor(DType dtype, const Shape& shape, std::size_t seed) {
    const std::size_t count = graphopt::Tensor{dtype, shape, {}}.numel();
    std::mt19937 generator(static_cast<std::mt19937::result_type>(seed));
    std::uniform_real_distribution<double> distribution(-1.0, 1.0);
    std::vector<double> data;
    data.reserve(count);
    for (std::size_t index = 0; index < count; ++index) {
        data.push_back(distribution(generator));
    }
    return make_tensor(dtype, shape, std::move(data));
}

Tensor run_output(const Graph& graph, NodeId input_id, const Tensor& input) {
    graphopt::InputBindings bindings;
    bindings.emplace(input_id, input);
    const graphopt::OutputBindings outputs =
        graphopt::Evaluator::run(graph, bindings);
    const auto found = outputs.find("y");
    if (found == outputs.end()) {
        throw std::runtime_error("missing output 'y'");
    }
    return found->second;
}

void expect_shape_equal(const Shape& actual,
                        std::initializer_list<std::int64_t> expected,
                        const std::string& context) {
    const Shape expected_shape = cshape(expected);
    check(graphopt::shape_equal(actual, expected_shape),
          context + ": got " + graphopt::shape_to_string(actual));
}

template <typename Function>
void expect_graph_error(Function&& function, const std::string& context) {
    try {
        function();
    } catch (const GraphError&) {
        return;
    }
    throw std::runtime_error("expected GraphError: " + context);
}

void check_output_equivalence(const Tensor& before, const Tensor& after,
                              const std::string& context) {
    const double error = graphopt::max_abs_error(before, after);
    check(error < 1e-5,
          context + ": maximum absolute error " + std::to_string(error));
}

void test_symbolic_broadcast_and_shapes() {
    Graph graph;
    const NodeId lhs = graph.add_input(
        "lhs", DType::Float32,
        Shape{Dim::symbolic("N"), Dim::constant(3), Dim::constant(4)});
    const NodeId rhs = graph.add_input(
        "rhs", DType::Float32,
        Shape{Dim::constant(1), Dim::constant(3), Dim::constant(1)});
    const NodeId add = graph.add_node(OpType::Add, "add", {lhs, rhs});
    const NodeId scale = add_constant(graph, "scale", DType::Float32,
                                      cshape({1}), {2.0});
    const NodeId multiply =
        graph.add_node(OpType::Mul, "multiply", {add, scale});
    graph.add_output("y", multiply);

    graphopt::ShapeInference::infer(graph);
    const Shape& output = graph.node(add).shape;
    check(output.size() == 3U, "Add rank");
    check(output[0].is_symbol() && output[0].symbol == "N",
          "batch symbol should be preserved");
    check(output[1].value == 3 && output[2].value == 4,
          "broadcast result extents");
    check(graph.node(multiply).shape[0].symbol == "N" &&
              graph.node(multiply).shape[2].value == 4,
          "Mul should use the same bidirectional broadcast rules");

    Graph matmul_graph;
    const NodeId matrix = matmul_graph.add_input(
        "matrix", DType::Float32,
        Shape{Dim::symbolic("N"), Dim::constant(4)});
    const NodeId weight = add_constant(
        matmul_graph, "weight", DType::Float32, cshape({4, 5}),
        {1.0, 2.0, 3.0, 4.0, 5.0, 6.0, 7.0, 8.0, 9.0, 10.0,
         11.0, 12.0, 13.0, 14.0, 15.0, 16.0, 17.0, 18.0, 19.0,
         20.0});
    const NodeId matmul =
        matmul_graph.add_node(OpType::MatMul, "matmul", {matrix, weight});
    matmul_graph.add_output("y", matmul);
    graphopt::ShapeInference::infer(matmul_graph);
    check(matmul_graph.node(matmul).shape[0].symbol == "N" &&
              matmul_graph.node(matmul).shape[1].value == 5,
          "MatMul symbolic batch inference");

    Graph shape_graph;
    const NodeId image = shape_graph.add_input(
        "image", DType::Float32,
        Shape{Dim::symbolic("N"), Dim::constant(3), Dim::constant(32),
              Dim::constant(32)});
    const NodeId kernel = add_constant(
        shape_graph, "kernel", DType::Float32, cshape({8, 3, 3, 3}),
        std::vector<double>(8U * 3U * 3U * 3U, 1.0));
    const NodeId conv = shape_graph.add_node(OpType::Conv2D, "conv",
                                             {image, kernel});
    Node& conv_node = shape_graph.node(conv);
    conv_node.conv.kernel = {3, 3};
    conv_node.conv.stride = {2, 2};
    conv_node.conv.padding = {1, 1};
    conv_node.conv.dilation = {1, 1};
    shape_graph.add_output("y", conv);
    graphopt::ShapeInference::infer(shape_graph);
    check(conv_node.shape[0].symbol == "N", "Conv batch symbol");
    check(conv_node.shape[1].value == 8, "Conv output channels");
    check(conv_node.shape[2].value == 16 && conv_node.shape[3].value == 16,
          "Conv output spatial formula");

    Graph reshape_graph;
    const NodeId source = reshape_graph.add_input(
        "source", DType::Float32, cshape({2, 6}));
    const NodeId reshape =
        reshape_graph.add_node(OpType::Reshape, "reshape", {source});
    reshape_graph.node(reshape).reshape_shape =
        Shape{Dim::infer(), Dim::constant(4)};
    reshape_graph.add_output("y", reshape);
    graphopt::ShapeInference::infer(reshape_graph);
    expect_shape_equal(reshape_graph.node(reshape).shape, {3, 4},
                       "Reshape -1 inference");

    Graph dynamic_reshape_graph;
    const NodeId dynamic_source = dynamic_reshape_graph.add_input(
        "source", DType::Float32,
        Shape{Dim::symbolic("N"), Dim::constant(12)});
    const NodeId dynamic_reshape = dynamic_reshape_graph.add_node(
        OpType::Reshape, "reshape", {dynamic_source});
    dynamic_reshape_graph.node(dynamic_reshape).reshape_shape =
        Shape{Dim::symbolic("N"), Dim::constant(3), Dim::constant(4)};
    dynamic_reshape_graph.add_output("y", dynamic_reshape);
    graphopt::ShapeInference::infer(dynamic_reshape_graph);
    const Shape& dynamic_shape =
        dynamic_reshape_graph.node(dynamic_reshape).shape;
    check(dynamic_shape[0].symbol == "N" && dynamic_shape[1].value == 3 &&
              dynamic_shape[2].value == 4,
          "symbolic Reshape target");
    Tensor dynamic_input =
        random_tensor(DType::Float32, cshape({2, 12}), 5U);
    const Tensor dynamic_output =
        run_output(dynamic_reshape_graph, dynamic_source, dynamic_input);
    expect_shape_equal(dynamic_output.shape, {2, 3, 4},
                       "runtime symbolic Reshape");

    Graph transpose_graph;
    const NodeId transpose_source = transpose_graph.add_input(
        "source", DType::Float32, cshape({2, 3, 4}));
    const NodeId transpose = transpose_graph.add_node(
        OpType::Transpose, "transpose", {transpose_source});
    transpose_graph.node(transpose).perm = {0, 2, 1};
    transpose_graph.add_output("y", transpose);
    graphopt::ShapeInference::infer(transpose_graph);
    expect_shape_equal(transpose_graph.node(transpose).shape, {2, 4, 3},
                       "Transpose inference");

    Graph concat_graph;
    const NodeId left = concat_graph.add_input(
        "left", DType::Float32,
        Shape{Dim::symbolic("N"), Dim::constant(3), Dim::constant(4)});
    const NodeId right = concat_graph.add_input(
        "right", DType::Float32,
        Shape{Dim::symbolic("N"), Dim::constant(3), Dim::constant(4)});
    const NodeId concat =
        concat_graph.add_node(OpType::Concat, "concat", {left, right});
    concat_graph.node(concat).concat_axis = 2;
    concat_graph.add_output("y", concat);
    graphopt::ShapeInference::infer(concat_graph);
    const Shape& concat_shape = concat_graph.node(concat).shape;
    check(concat_shape[0].symbol == "N", "Concat batch symbol");
    check(concat_shape[2].value == 8, "Concat axis sum");
}

void test_shape_conflicts_and_cycles() {
    Graph broadcast_graph;
    const NodeId lhs = broadcast_graph.add_input(
        "lhs", DType::Float32,
        Shape{Dim::symbolic("N"), Dim::constant(3)});
    const NodeId rhs = add_constant(broadcast_graph, "rhs", DType::Float32,
                                    cshape({2, 3}),
                                    {1.0, 2.0, 3.0, 4.0, 5.0, 6.0});
    const NodeId add = broadcast_graph.add_node(OpType::Add, "add", {lhs, rhs});
    broadcast_graph.add_output("y", add);
    expect_graph_error(
        [&broadcast_graph]() {
            graphopt::ShapeInference::infer(broadcast_graph);
        },
        "symbolic N cannot broadcast with constant 2");

    Graph dtype_graph;
    const NodeId float_lhs = dtype_graph.add_input(
        "float_lhs", DType::Float32, cshape({2, 2}));
    const NodeId float_rhs = dtype_graph.add_input(
        "float_rhs", DType::Float64, cshape({2, 2}));
    const NodeId dtype_add =
        dtype_graph.add_node(OpType::Add, "dtype_add", {float_lhs, float_rhs});
    dtype_graph.add_output("y", dtype_add);
    expect_graph_error(
        [&dtype_graph]() {
            graphopt::ShapeInference::infer(dtype_graph);
        },
        "Add dtype mismatch");

    Graph bad_reshape;
    const NodeId source =
        bad_reshape.add_input("source", DType::Float32, cshape({2, 6}));
    const NodeId reshape =
        bad_reshape.add_node(OpType::Reshape, "reshape", {source});
    bad_reshape.node(reshape).reshape_shape =
        Shape{Dim::infer(), Dim::infer()};
    bad_reshape.add_output("y", reshape);
    expect_graph_error(
        [&bad_reshape]() {
            graphopt::ShapeInference::infer(bad_reshape);
        },
        "multiple Reshape -1 dimensions");

    Graph bad_concat;
    const NodeId first = bad_concat.add_input(
        "first", DType::Float32,
        Shape{Dim::symbolic("N"), Dim::constant(3), Dim::constant(4)});
    const NodeId second = bad_concat.add_input(
        "second", DType::Float32,
        Shape{Dim::symbolic("N"), Dim::constant(2), Dim::constant(4)});
    const NodeId concat =
        bad_concat.add_node(OpType::Concat, "concat", {first, second});
    bad_concat.node(concat).concat_axis = 2;
    bad_concat.add_output("y", concat);
    expect_graph_error(
        [&bad_concat]() {
            graphopt::ShapeInference::infer(bad_concat);
        },
        "Concat non-axis conflict");

    Graph cyclic;
    static_cast<void>(cyclic.add_input("source", DType::Float32, cshape({2})));
    const NodeId first_cycle =
        cyclic.add_node(OpType::Add, "first_cycle", {2U});
    const NodeId second_cycle =
        cyclic.add_node(OpType::Add, "second_cycle", {first_cycle});
    cyclic.add_output("y", second_cycle);
    expect_graph_error(
        [&cyclic]() {
            cyclic.validate_dag();
        },
        "cycle detection");
}

void test_constant_folding_and_dce() {
    Graph graph;
    const NodeId lhs =
        add_constant(graph, "lhs", DType::Float32, cshape({2}), {1.0, 2.0});
    const NodeId rhs =
        add_constant(graph, "rhs", DType::Float32, cshape({2}), {3.0, 4.0});
    const NodeId add = graph.add_node(OpType::Add, "add", {lhs, rhs});
    const NodeId factor = add_constant(graph, "factor", DType::Float32,
                                       cshape({2}), {2.0, 2.0});
    const NodeId product =
        graph.add_node(OpType::Mul, "product", {add, factor});
    graph.add_output("y", product);

    const NodeId dead_lhs = add_constant(graph, "dead_lhs", DType::Float32,
                                         cshape({1}), {10.0});
    const NodeId dead_rhs = add_constant(graph, "dead_rhs", DType::Float32,
                                         cshape({1}), {20.0});
    const NodeId dead =
        graph.add_node(OpType::Add, "dead", {dead_lhs, dead_rhs});

    const graphopt::OptimizeReport report = graphopt::Optimizer::optimize(graph);
    check(report.folded_constants >= 2U,
          "constant chain should fold Add then Mul");
    check(graph.find_node("dead") == graphopt::kInvalidNode,
          "dead branch should be eliminated");
    check(graph.find_node("add") == graphopt::kInvalidNode,
          "folded Add payload should be absorbed by DCE");
    check(graph.nodes().size() == 1U,
          "only the live folded constant should remain");

    const Tensor output = run_output(graph, graphopt::kInvalidNode, Tensor{});
    expect_shape_equal(output.shape, {2}, "folded output shape");
    check(output.data[0] == 8.0 && output.data[1] == 12.0,
          "folded numeric result");
    static_cast<void>(dead);
}

Graph build_conv_bn_graph(bool shared_branch) {
    Graph graph;
    const NodeId input = graph.add_input("input", DType::Float32,
                                         cshape({1, 3, 5, 5}));
    std::vector<double> weight_values;
    weight_values.reserve(2U * 3U * 3U * 3U);
    for (std::size_t index = 0; index < 2U * 3U * 3U * 3U; ++index) {
        weight_values.push_back(static_cast<double>(index) / 20.0 - 0.5);
    }
    const NodeId weight = add_constant(graph, "weight", DType::Float32,
                                       cshape({2, 3, 3, 3}),
                                       std::move(weight_values));
    const NodeId bias = add_constant(graph, "conv_bias", DType::Float32,
                                     cshape({2}), {0.25, -0.25});
    const NodeId conv = graph.add_node(OpType::Conv2D, "conv",
                                       {input, weight, bias});
    Node& conv_node = graph.node(conv);
    conv_node.conv.kernel = {3, 3};
    conv_node.conv.stride = {1, 1};
    conv_node.conv.padding = {1, 1};
    conv_node.conv.dilation = {1, 1};

    const NodeId scale = add_constant(graph, "bn_scale", DType::Float32,
                                      cshape({2}), {1.2, 0.8});
    const NodeId beta = add_constant(graph, "bn_beta", DType::Float32,
                                     cshape({2}), {0.1, -0.2});
    const NodeId mean = add_constant(graph, "bn_mean", DType::Float32,
                                     cshape({2}), {0.3, 0.4});
    const NodeId variance = add_constant(graph, "bn_variance", DType::Float32,
                                         cshape({2}), {0.5, 0.7});
    const NodeId batch_norm = graph.add_node(
        OpType::BatchNorm, "batch_norm", {conv, scale, beta, mean, variance});
    graph.node(batch_norm).epsilon = 1e-5;
    graph.add_output("y", batch_norm);

    if (shared_branch) {
        const NodeId relu = graph.add_node(OpType::Relu, "conv_relu", {conv});
        graph.add_output("branch", relu);
    }
    return graph;
}

void test_conv_batch_norm_fusion_and_shared_branch() {
    Graph original = build_conv_bn_graph(false);
    const NodeId input_id = original.find_node("input");
    const NodeId original_weight_id = original.find_node("weight");
    const NodeId original_bias_id = original.find_node("conv_bias");
    const NodeId original_bn_id = original.find_node("batch_norm");
    const Tensor original_weight = make_tensor(
        original.node(original_weight_id).dtype,
        original.node(original_weight_id).shape,
        original.node(original_weight_id).values);
    const std::vector<double> original_bias =
        original.node(original_bias_id).values;
    const std::vector<double> gamma =
        original.node(original.find_node("bn_scale")).values;
    const std::vector<double> beta =
        original.node(original.find_node("bn_beta")).values;
    const std::vector<double> mean =
        original.node(original.find_node("bn_mean")).values;
    const std::vector<double> variance =
        original.node(original.find_node("bn_variance")).values;
    const double epsilon = original.node(original_bn_id).epsilon;
    const Tensor input = random_tensor(DType::Float32, cshape({1, 3, 5, 5}), 7U);

    graphopt::ShapeInference::infer(original);
    const Tensor before = run_output(original, input_id, input);

    Graph optimized = original;
    const graphopt::OptimizeReport report =
        graphopt::Optimizer::optimize(optimized);
    check(report.fused_conv_batch_norm == 1U,
          "Conv2D + BatchNorm should be fused");
    check(optimized.find_node("batch_norm") == graphopt::kInvalidNode,
          "BatchNorm node should be removed");
    const NodeId conv_id = optimized.find_node("conv");
    check(conv_id != graphopt::kInvalidNode, "Conv2D node should remain");
    check(optimized.node(conv_id).inputs.size() == 3U,
          "folded Conv2D should receive a folded bias");
    const Node& folded_weight_node =
        optimized.node(optimized.node(conv_id).inputs[1]);
    const Node& folded_bias_node =
        optimized.node(optimized.node(conv_id).inputs[2]);
    check(folded_weight_node.op == OpType::Constant &&
              folded_bias_node.op == OpType::Constant,
          "folded Conv2D parameters should be constants");
    std::vector<double> expected_weight = original_weight.data;
    std::vector<double> expected_bias(original_bias.size(), 0.0);
    const std::size_t output_channels = original_bias.size();
    const std::size_t block_size =
        expected_weight.size() / output_channels;
    for (std::size_t channel = 0; channel < output_channels; ++channel) {
        const double scale = gamma[channel] /
                             std::sqrt(variance[channel] + epsilon);
        for (std::size_t element = 0; element < block_size; ++element) {
            expected_weight[channel * block_size + element] *= scale;
        }
        expected_bias[channel] =
            (original_bias[channel] - mean[channel]) * scale + beta[channel];
    }
    const Tensor expected_weight_tensor =
        make_tensor(DType::Float32, original_weight.shape,
                    std::move(expected_weight));
    const Tensor expected_bias_tensor =
        make_tensor(DType::Float32, cshape({2}), std::move(expected_bias));
    const Tensor folded_weight = make_tensor(
        folded_weight_node.dtype, folded_weight_node.shape,
        folded_weight_node.values);
    const Tensor folded_bias = make_tensor(
        folded_bias_node.dtype, folded_bias_node.shape,
        folded_bias_node.values);
    check_output_equivalence(expected_weight_tensor, folded_weight,
                             "Conv2D folded weight formula");
    check_output_equivalence(expected_bias_tensor, folded_bias,
                             "Conv2D folded bias formula");
    const Tensor after = run_output(optimized, input_id, input);
    check_output_equivalence(before, after,
                             "Conv2D + BatchNorm numeric equivalence");

    Graph shared_original = build_conv_bn_graph(true);
    graphopt::ShapeInference::infer(shared_original);
    Graph shared_optimized = shared_original;
    const graphopt::OptimizeReport shared_report =
        graphopt::Optimizer::optimize(shared_optimized);
    check(shared_report.fused_conv_batch_norm == 0U,
          "shared Conv2D output must block BatchNorm folding");
    check(shared_optimized.find_node("batch_norm") != graphopt::kInvalidNode,
          "shared branch should retain BatchNorm");
    const Tensor shared_after = run_output(shared_optimized, input_id, input);
    check_output_equivalence(run_output(shared_original, input_id, input),
                             shared_after,
                             "shared branch final output equivalence");
}

void test_matmul_add_activation_fusion() {
    Graph graph;
    const NodeId input =
        graph.add_input("input", DType::Float32, cshape({2, 3}));
    const NodeId weight = add_constant(
        graph, "weight", DType::Float32, cshape({3, 4}),
        {0.5, -0.2, 0.1, 0.3,  0.4, 0.6, -0.5, 0.2,
         0.7, 0.1, 0.8, -0.3});
    const NodeId bias = add_constant(graph, "bias", DType::Float32,
                                     cshape({4}), {0.1, 0.2, -0.1, 0.05});
    const NodeId matmul =
        graph.add_node(OpType::MatMul, "matmul", {input, weight});
    const NodeId add = graph.add_node(OpType::Add, "add", {matmul, bias});
    const NodeId relu = graph.add_node(OpType::Relu, "relu", {add});
    graph.add_output("y", relu);

    graphopt::ShapeInference::infer(graph);
    const Tensor before =
        run_output(graph, input, random_tensor(DType::Float32, cshape({2, 3}), 11U));

    const graphopt::OptimizeReport report = graphopt::Optimizer::optimize(graph);
    check(report.fused_matmul_add == 1U, "MatMul + Add should become Gemm");
    check(report.fused_gemm_activation == 1U,
          "Gemm + activation should become FusedGemm");
    check(graph.find_node("matmul") == graphopt::kInvalidNode,
          "MatMul node should be removed");
    check(graph.find_node("add") == graphopt::kInvalidNode,
          "Gemm node should be absorbed by FusedGemm");
    const NodeId fused_id = graph.find_node("relu");
    check(fused_id != graphopt::kInvalidNode, "FusedGemm should remain");
    check(graph.node(fused_id).op == OpType::FusedGemm,
          "activation node should be rewritten to FusedGemm");
    check(graph.node(fused_id).gemm.activation == Activation::Relu,
          "FusedGemm activation attribute");

    const Tensor after = run_output(
        graph, input, random_tensor(DType::Float32, cshape({2, 3}), 11U));
    check_output_equivalence(before, after,
                             "MatMul + Add + Relu numeric equivalence");
}

void test_reshape_and_transpose_cleanup() {
    Graph reshape_graph;
    const NodeId source =
        reshape_graph.add_input("source", DType::Float32, cshape({2, 6}));
    const NodeId first =
        reshape_graph.add_node(OpType::Reshape, "first", {source});
    reshape_graph.node(first).reshape_shape = cshape({3, 4});
    const NodeId second =
        reshape_graph.add_node(OpType::Reshape, "second", {first});
    reshape_graph.node(second).reshape_shape = cshape({2, 6});
    reshape_graph.add_output("y", second);

    graphopt::ShapeInference::infer(reshape_graph);
    const Tensor source_value =
        random_tensor(DType::Float32, cshape({2, 6}), 21U);
    const Tensor before = run_output(reshape_graph, source, source_value);
    const graphopt::OptimizeReport report =
        graphopt::Optimizer::optimize(reshape_graph);
    check(report.eliminated_dead_nodes > 0U || reshape_graph.nodes().size() == 1U,
          "reshape chain should be simplified");
    check(reshape_graph.find_node("first") == graphopt::kInvalidNode &&
              reshape_graph.find_node("second") == graphopt::kInvalidNode,
          "inverse reshape chain should cancel");
    check(report.collapsed_reshapes == 1U,
          "reshape cancellation should be reported");
    const Tensor after = run_output(reshape_graph, source, source_value);
    check_output_equivalence(before, after, "reshape cancellation equivalence");

    Graph transpose_graph;
    const NodeId transpose_source =
        transpose_graph.add_input("source", DType::Float32, cshape({2, 3, 4}));
    const NodeId first_transpose = transpose_graph.add_node(
        OpType::Transpose, "first_transpose", {transpose_source});
    transpose_graph.node(first_transpose).perm = {1, 0, 2};
    const NodeId second_transpose = transpose_graph.add_node(
        OpType::Transpose, "second_transpose", {first_transpose});
    transpose_graph.node(second_transpose).perm = {1, 0, 2};
    transpose_graph.add_output("y", second_transpose);

    graphopt::ShapeInference::infer(transpose_graph);
    const Tensor transpose_value =
        random_tensor(DType::Float32, cshape({2, 3, 4}), 22U);
    const Tensor transpose_before =
        run_output(transpose_graph, transpose_source, transpose_value);
    const graphopt::OptimizeReport transpose_report =
        graphopt::Optimizer::optimize(transpose_graph);
    check(transpose_graph.find_node("first_transpose") ==
              graphopt::kInvalidNode &&
              transpose_graph.find_node("second_transpose") ==
                  graphopt::kInvalidNode,
          "inverse transpose chain should cancel");
    check(transpose_report.cancelled_transposes == 1U,
          "transpose cancellation should be reported");
    const Tensor transpose_after =
        run_output(transpose_graph, transpose_source, transpose_value);
    check_output_equivalence(transpose_before, transpose_after,
                             "transpose cancellation equivalence");
}

}  // namespace

int main() {
    try {
        test_symbolic_broadcast_and_shapes();
        test_shape_conflicts_and_cycles();
        test_constant_folding_and_dce();
        test_conv_batch_norm_fusion_and_shared_branch();
        test_matmul_add_activation_fusion();
        test_reshape_and_transpose_cleanup();
    } catch (const std::exception& error) {
        std::cerr << "FAILED: " << error.what() << '\n';
        return 1;
    }
    std::cout << "graphopt tests passed\n";
    return 0;
}
