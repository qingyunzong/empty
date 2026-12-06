#include "graphopt/optimizer.hpp"

#include <cmath>
#include <limits>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "graphopt/evaluator.hpp"
#include "graphopt/shape_inference.hpp"

namespace graphopt {
namespace {

bool is_output_source(const Graph& graph, NodeId node_id) {
    for (const GraphOutput& output : graph.outputs()) {
        if (output.source == node_id) {
            return true;
        }
    }
    return false;
}

bool has_single_consumer(const Graph& graph, NodeId value_id,
                         NodeId consumer_id) {
    if (is_output_source(graph, value_id)) {
        return false;
    }
    std::size_t references = 0;
    for (const auto& entry : graph.nodes()) {
        const Node& node = entry.second;
        for (NodeId input : node.inputs) {
            if (input == value_id) {
                if (node.id != consumer_id) {
                    return false;
                }
                ++references;
            }
        }
    }
    return references == 1U;
}

bool has_copy_zero(const Shape& shape) {
    for (const Dim& dim : shape) {
        if (dim.is_constant() && dim.value == 0) {
            return true;
        }
    }
    return false;
}

Activation activation_from_op(OpType op) {
    switch (op) {
        case OpType::Relu:
            return Activation::Relu;
        case OpType::Sigmoid:
            return Activation::Sigmoid;
        case OpType::Tanh:
            return Activation::Tanh;
        default:
            return Activation::None;
    }
}

bool is_activation(OpType op) {
    return activation_from_op(op) != Activation::None;
}

void reset_to_constant(Node& node, Tensor value) {
    node.op = OpType::Constant;
    node.inputs.clear();
    node.dtype = value.dtype;
    node.shape = std::move(value.shape);
    node.values = std::move(value.data);
    node.conv = Conv2DAttrs{};
    node.epsilon = 1e-5;
    node.reshape_shape.clear();
    node.perm.clear();
    node.concat_axis = 0;
    node.gemm = GemmAttrs{};
}

std::map<NodeId, Tensor> collect_constants(const Graph& graph) {
    std::map<NodeId, Tensor> constants;
    for (const auto& entry : graph.nodes()) {
        const Node& node = entry.second;
        if (node.op == OpType::Constant) {
            Tensor value;
            value.dtype = node.dtype;
            value.shape = node.shape;
            value.data = node.values;
            constants.emplace(node.id, std::move(value));
        }
    }
    return constants;
}

bool all_inputs_available(const Node& node,
                          const std::map<NodeId, Tensor>& values) {
    for (NodeId input : node.inputs) {
        if (values.find(input) == values.end()) {
            return false;
        }
    }
    return true;
}

}  // namespace

std::size_t Optimizer::fold_constants(Graph& graph) {
    std::size_t folded = 0;
    bool progress = true;
    while (progress) {
        progress = false;
        const std::vector<NodeId> order = graph.topological_order();
        std::map<NodeId, Tensor> constants = collect_constants(graph);

        for (NodeId id : order) {
            Node& node = graph.node(id);
            if (node.op == OpType::Input || node.op == OpType::Constant) {
                continue;
            }
            if (!all_inputs_available(node, constants)) {
                continue;
            }

            Tensor value = Evaluator::evaluate_node(graph, id, constants);
            constants[id] = value;
            reset_to_constant(node, std::move(value));
            ++folded;
            progress = true;
        }
    }
    return folded;
}

std::size_t Optimizer::eliminate_dead_nodes(Graph& graph) {
    const std::vector<NodeId> order = graph.topological_order();
    std::set<NodeId> live;
    std::vector<NodeId> work;
    for (const GraphOutput& output : graph.outputs()) {
        live.insert(output.source);
        work.push_back(output.source);
    }
    while (!work.empty()) {
        const NodeId current = work.back();
        work.pop_back();
        for (NodeId input : graph.node(current).inputs) {
            if (live.insert(input).second) {
                work.push_back(input);
            }
        }
    }

    std::size_t removed = 0;
    for (std::size_t reverse = order.size(); reverse > 0; --reverse) {
        const NodeId id = order[reverse - 1];
        if (live.find(id) == live.end()) {
            graph.erase_node(id);
            ++removed;
        }
    }
    return removed;
}

std::size_t Optimizer::fuse_conv_batch_norm(Graph& graph) {
    std::size_t fused = 0;
    bool progress = true;
    while (progress) {
        progress = false;
        const std::vector<NodeId> order = graph.topological_order();
        for (NodeId bn_id : order) {
            const Node& bn_node = graph.node(bn_id);
            if (bn_node.op != OpType::BatchNorm || bn_node.inputs.size() != 5U) {
                continue;
            }
            const Node& conv_node = graph.node(bn_node.inputs[0]);
            if (conv_node.op != OpType::Conv2D ||
                (conv_node.inputs.size() != 2U &&
                 conv_node.inputs.size() != 3U)) {
                continue;
            }
            if (!has_single_consumer(graph, conv_node.id, bn_node.id)) {
                continue;
            }

            const Node& weight_node = graph.node(conv_node.inputs[1]);
            const Node& scale_node = graph.node(bn_node.inputs[1]);
            const Node& beta_node = graph.node(bn_node.inputs[2]);
            const Node& mean_node = graph.node(bn_node.inputs[3]);
            const Node& variance_node = graph.node(bn_node.inputs[4]);
            if (weight_node.op != OpType::Constant ||
                scale_node.op != OpType::Constant ||
                beta_node.op != OpType::Constant ||
                mean_node.op != OpType::Constant ||
                variance_node.op != OpType::Constant) {
                continue;
            }
            if (conv_node.inputs.size() == 3U &&
                graph.node(conv_node.inputs[2]).op != OpType::Constant) {
                continue;
            }
            if (!std::isfinite(bn_node.epsilon) || bn_node.epsilon <= 0.0) {
                continue;
            }
            if (weight_node.shape.size() != 4U ||
                weight_node.shape[0].is_symbol() ||
                weight_node.shape[0].is_infer()) {
                continue;
            }
            const std::size_t output_channels =
                static_cast<std::size_t>(weight_node.shape[0].value);
            if (output_channels == 0 ||
                weight_node.values.size() %
                    output_channels != 0) {
                continue;
            }
            const std::size_t block_size =
                weight_node.values.size() / output_channels;
            if (scale_node.values.size() != output_channels ||
                beta_node.values.size() != output_channels ||
                mean_node.values.size() != output_channels ||
                variance_node.values.size() != output_channels) {
                continue;
            }
            if (conv_node.inputs.size() == 3U &&
                graph.node(conv_node.inputs[2]).values.size() != output_channels) {
                continue;
            }

            Tensor folded_weight;
            folded_weight.dtype = weight_node.dtype;
            folded_weight.shape = weight_node.shape;
            folded_weight.data = weight_node.values;
            Tensor folded_bias;
            folded_bias.dtype = weight_node.dtype;
            folded_bias.shape = Shape{Dim::constant(
                static_cast<std::int64_t>(output_channels))};
            folded_bias.data.assign(output_channels, 0.0);

            bool valid_scale = true;
            std::vector<double> channel_scale(output_channels, 0.0);
            for (std::size_t channel = 0; channel < output_channels; ++channel) {
                const double denominator =
                    variance_node.values[channel] + bn_node.epsilon;
                if (!(denominator > 0.0) || !std::isfinite(denominator)) {
                    valid_scale = false;
                    break;
                }
                channel_scale[channel] =
                    scale_node.values[channel] / std::sqrt(denominator);
            }
            if (!valid_scale) {
                continue;
            }

            for (std::size_t channel = 0; channel < output_channels; ++channel) {
                const double scale = channel_scale[channel];
                for (std::size_t element = 0; element < block_size; ++element) {
                    folded_weight.data[channel * block_size + element] *= scale;
                }
                const double original_bias =
                    conv_node.inputs.size() == 3U
                        ? graph.node(conv_node.inputs[2]).values[channel]
                        : 0.0;
                folded_bias.data[channel] =
                    (original_bias - mean_node.values[channel]) * scale +
                    beta_node.values[channel];
            }

            const NodeId new_weight_id =
                graph.add_constant("", std::move(folded_weight));
            const NodeId new_bias_id =
                graph.add_constant("", std::move(folded_bias));

            Node& mutable_conv = graph.node(conv_node.id);
            mutable_conv.inputs.resize(3U);
            mutable_conv.inputs[1] = new_weight_id;
            mutable_conv.inputs[2] = new_bias_id;

            graph.redirect_inputs(bn_id, conv_node.id);
            graph.redirect_outputs(bn_id, conv_node.id);
            graph.erase_node(bn_id);
            ++fused;
            progress = true;
            break;
        }
    }
    return fused;
}

std::size_t Optimizer::fuse_matmul_add(Graph& graph) {
    std::size_t fused = 0;
    bool progress = true;
    while (progress) {
        progress = false;
        const std::vector<NodeId> order = graph.topological_order();
        for (NodeId add_id : order) {
            const Node& add_node = graph.node(add_id);
            if (add_node.op != OpType::Add || add_node.inputs.size() != 2U ||
                add_node.shape.size() != 2U) {
                continue;
            }

            NodeId matmul_id = kInvalidNode;
            NodeId bias_id = kInvalidNode;
            for (std::size_t index = 0; index < 2U; ++index) {
                const NodeId candidate = add_node.inputs[index];
                if (graph.node(candidate).op == OpType::MatMul) {
                    matmul_id = candidate;
                    bias_id = add_node.inputs[1U - index];
                    break;
                }
            }
            if (matmul_id == kInvalidNode || bias_id == kInvalidNode) {
                continue;
            }
            const Node& matmul_node = graph.node(matmul_id);
            if (matmul_node.inputs.size() != 2U ||
                matmul_node.shape.size() != 2U) {
                continue;
            }
            const Node& lhs_node = graph.node(matmul_node.inputs[0]);
            const Node& rhs_node = graph.node(matmul_node.inputs[1]);
            if (lhs_node.shape.size() != 2U || rhs_node.shape.size() != 2U) {
                continue;
            }
            if (!has_single_consumer(graph, matmul_id, add_id)) {
                continue;
            }

            Node& mutable_add = graph.node(add_id);
            mutable_add.op = OpType::Gemm;
            mutable_add.inputs = {matmul_node.inputs[0],
                                  matmul_node.inputs[1],
                                  bias_id};
            mutable_add.gemm = GemmAttrs{};
            graph.erase_node(matmul_id);
            ++fused;
            progress = true;
            break;
        }
    }
    return fused;
}

std::size_t Optimizer::fuse_gemm_activation(Graph& graph) {
    std::size_t fused = 0;
    bool progress = true;
    while (progress) {
        progress = false;
        const std::vector<NodeId> order = graph.topological_order();
        for (NodeId activation_id : order) {
            const Node& activation_node = graph.node(activation_id);
            if (!is_activation(activation_node.op) ||
                activation_node.inputs.size() != 1U) {
                continue;
            }
            const NodeId gemm_id = activation_node.inputs[0];
            const Node& gemm_node = graph.node(gemm_id);
            if (gemm_node.op != OpType::Gemm || gemm_node.inputs.size() != 3U) {
                continue;
            }
            if (!has_single_consumer(graph, gemm_id, activation_id)) {
                continue;
            }

            const Activation activation =
                activation_from_op(activation_node.op);
            Node& mutable_activation = graph.node(activation_id);
            mutable_activation.op = OpType::FusedGemm;
            mutable_activation.inputs = gemm_node.inputs;
            mutable_activation.gemm = gemm_node.gemm;
            mutable_activation.gemm.activation = activation;
            mutable_activation.dtype = gemm_node.dtype;
            mutable_activation.shape = activation_node.shape;
            graph.erase_node(gemm_id);
            ++fused;
            progress = true;
            break;
        }
    }
    return fused;
}

namespace {

struct CleanupStats {
    std::size_t collapsed_reshapes = 0;
    std::size_t cancelled_transposes = 0;
    std::size_t simplified_identities = 0;
};

CleanupStats collapse_reshape_transpose_impl(Graph& graph) {
    std::size_t collapsed_reshapes = 0;
    std::size_t cancelled_transposes = 0;
    std::size_t simplified_identities = 0;
    bool progress = true;
    while (progress) {
        progress = false;
        const std::vector<NodeId> order = graph.topological_order();

        for (NodeId id : order) {
            const Node& node = graph.node(id);
            if (node.op != OpType::Identity || node.inputs.size() != 1U) {
                continue;
            }
            const NodeId upstream = node.inputs[0];
            graph.redirect_inputs(id, upstream);
            graph.redirect_outputs(id, upstream);
            graph.erase_node(id);
            ++simplified_identities;
            progress = true;
            break;
        }
        if (progress) {
            continue;
        }

        for (NodeId id : order) {
            const Node& node = graph.node(id);
            if (node.op != OpType::Transpose || node.inputs.size() != 1U ||
                node.perm.size() != node.shape.size()) {
                continue;
            }
            bool identity_perm = true;
            for (std::size_t axis = 0; axis < node.perm.size(); ++axis) {
                if (node.perm[axis] != static_cast<std::int64_t>(axis)) {
                    identity_perm = false;
                    break;
                }
            }
            if (!identity_perm) {
                continue;
            }
            const NodeId upstream = node.inputs[0];
            graph.redirect_inputs(id, upstream);
            graph.redirect_outputs(id, upstream);
            graph.erase_node(id);
            ++cancelled_transposes;
            progress = true;
            break;
        }
        if (progress) {
            continue;
        }

        for (NodeId second_id : order) {
            const Node& second = graph.node(second_id);
            if (second.op != OpType::Transpose || second.inputs.size() != 1U) {
                continue;
            }
            const NodeId first_id = second.inputs[0];
            const Node& first = graph.node(first_id);
            if (first.op != OpType::Transpose || first.inputs.size() != 1U) {
                continue;
            }
            if (first.perm.size() != second.perm.size() ||
                !has_single_consumer(graph, first_id, second_id)) {
                continue;
            }

            const std::size_t rank = second.perm.size();
            std::vector<std::int64_t> composed(rank, 0);
            bool valid = true;
            std::set<std::size_t> seen;
            for (std::size_t axis = 0; axis < rank; ++axis) {
                const std::int64_t middle = second.perm[axis];
                if (middle < 0 ||
                    static_cast<std::size_t>(middle) >= first.perm.size()) {
                    valid = false;
                    break;
                }
                const std::int64_t source =
                    first.perm[static_cast<std::size_t>(middle)];
                if (source < 0 ||
                    static_cast<std::size_t>(source) >= rank ||
                    !seen.insert(static_cast<std::size_t>(source)).second) {
                    valid = false;
                    break;
                }
                composed[axis] = source;
            }
            if (!valid) {
                continue;
            }

            bool identity_perm = true;
            for (std::size_t axis = 0; axis < rank; ++axis) {
                if (composed[axis] != static_cast<std::int64_t>(axis)) {
                    identity_perm = false;
                    break;
                }
            }
            const NodeId upstream = first.inputs[0];
            if (identity_perm) {
                graph.redirect_inputs(second_id, upstream);
                graph.redirect_outputs(second_id, upstream);
                graph.erase_node(second_id);
                graph.erase_node(first_id);
            } else {
                Node& mutable_second = graph.node(second_id);
                mutable_second.inputs[0] = upstream;
                mutable_second.perm = std::move(composed);
                graph.erase_node(first_id);
            }
            ++cancelled_transposes;
            progress = true;
            break;
        }
        if (progress) {
            continue;
        }

        for (NodeId second_id : order) {
            const Node& second = graph.node(second_id);
            if (second.op != OpType::Reshape || second.inputs.size() != 1U) {
                continue;
            }
            const NodeId first_id = second.inputs[0];
            const Node& first = graph.node(first_id);
            if (first.op != OpType::Reshape || first.inputs.size() != 1U) {
                continue;
            }
            if (!has_single_consumer(graph, first_id, second_id)) {
                continue;
            }
            const NodeId upstream = first.inputs[0];
            if (shape_equal(second.shape, graph.node(upstream).shape)) {
                graph.redirect_inputs(second_id, upstream);
                graph.redirect_outputs(second_id, upstream);
                graph.erase_node(second_id);
                graph.erase_node(first_id);
            } else if (!has_copy_zero(second.reshape_shape)) {
                Node& mutable_second = graph.node(second_id);
                mutable_second.inputs[0] = upstream;
                graph.erase_node(first_id);
            } else {
                continue;
            }
            ++collapsed_reshapes;
            progress = true;
            break;
        }
        if (progress) {
            continue;
        }

        for (NodeId id : order) {
            const Node& node = graph.node(id);
            if (node.op != OpType::Reshape || node.inputs.size() != 1U) {
                continue;
            }
            const NodeId upstream = node.inputs[0];
            if (!shape_equal(node.shape, graph.node(upstream).shape)) {
                continue;
            }
            graph.redirect_inputs(id, upstream);
            graph.redirect_outputs(id, upstream);
            graph.erase_node(id);
            ++collapsed_reshapes;
            progress = true;
            break;
        }
    }

    return CleanupStats{collapsed_reshapes, cancelled_transposes,
                        simplified_identities};
}

}  // namespace

std::size_t Optimizer::collapse_reshape_transpose(Graph& graph) {
    const CleanupStats stats = collapse_reshape_transpose_impl(graph);
    return stats.collapsed_reshapes + stats.cancelled_transposes +
           stats.simplified_identities;
}

OptimizeReport Optimizer::optimize(Graph& graph,
                                   const OptimizeOptions& options) {
    OptimizeReport report;
    graph.validate_dag();
    ShapeInference::infer(graph);

    if (options.constant_folding) {
        report.folded_constants += fold_constants(graph);
    }
    if (options.dead_code_elimination) {
        report.eliminated_dead_nodes += eliminate_dead_nodes(graph);
    }

    bool progress = true;
    while (progress) {
        progress = false;
        if (options.conv_batch_norm_fusion) {
            const std::size_t count = fuse_conv_batch_norm(graph);
            report.fused_conv_batch_norm += count;
            progress = progress || count != 0U;
        }
        if (options.matmul_add_fusion) {
            const std::size_t count = fuse_matmul_add(graph);
            report.fused_matmul_add += count;
            progress = progress || count != 0U;
        }
        if (options.gemm_activation_fusion) {
            const std::size_t count = fuse_gemm_activation(graph);
            report.fused_gemm_activation += count;
            progress = progress || count != 0U;
        }
        if (options.reshape_transpose_simplification) {
            const CleanupStats stats = collapse_reshape_transpose_impl(graph);
            report.collapsed_reshapes += stats.collapsed_reshapes;
            report.cancelled_transposes += stats.cancelled_transposes;
            report.simplified_identities += stats.simplified_identities;
            progress = progress ||
                       stats.collapsed_reshapes != 0U ||
                       stats.cancelled_transposes != 0U ||
                       stats.simplified_identities != 0U;
        }
        if (options.dead_code_elimination) {
            const std::size_t count = eliminate_dead_nodes(graph);
            report.eliminated_dead_nodes += count;
            progress = progress || count != 0U;
        }
    }

    if (options.dead_code_elimination) {
        report.eliminated_dead_nodes += eliminate_dead_nodes(graph);
    }
    ShapeInference::infer(graph);
    graph.validate_dag();
    return report;
}

}  // namespace graphopt
