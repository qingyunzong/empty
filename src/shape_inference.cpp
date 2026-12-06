#include "graphopt/shape_inference.hpp"

#include <cmath>
#include <limits>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

namespace graphopt {
namespace {

std::string node_label(const Node& node) {
    return std::string(op_name(node.op)) + "('" + node.name + "')";
}

std::string dim_context(const Node& node, const std::string& detail) {
    return node_label(node) + ": " + detail;
}

void require_arity(const Node& node,
                   const std::vector<std::size_t>& allowed_sizes) {
    for (std::size_t allowed : allowed_sizes) {
        if (node.inputs.size() == allowed) {
            return;
        }
    }
    std::ostringstream message;
    message << node_label(node) << " has " << node.inputs.size()
            << " inputs; expected ";
    for (std::size_t index = 0; index < allowed_sizes.size(); ++index) {
        if (index != 0) {
            message << " or ";
        }
        message << allowed_sizes[index];
    }
    throw GraphError(message.str());
}

const Node& input_node(const Graph& graph, const Node& node,
                       std::size_t index) {
    if (index >= node.inputs.size()) {
        throw GraphError(node_label(node) + " is missing input " +
                         std::to_string(index));
    }
    return graph.node(node.inputs[index]);
}

void require_same_dtype(const Node& node, DType expected, DType actual,
                        const std::string& detail) {
    if (expected != actual) {
        throw GraphError(dim_context(node, detail + ": expected " +
                                              dtype_name(expected) + " but got " +
                                              dtype_name(actual)));
    }
}

void validate_dim(const Dim& dim, const Node& node, const std::string& detail) {
    if (dim.is_infer()) {
        throw GraphError(dim_context(node, detail + " contains an unresolved '?'"));
    }
    if (dim.is_symbol()) {
        if (dim.symbol.empty()) {
            throw GraphError(dim_context(node, detail + " has an empty symbol"));
        }
        return;
    }
    if (dim.value < 0) {
        throw GraphError(dim_context(node, detail + " has a negative dimension"));
    }
}

void validate_shape(const Shape& shape, const Node& node,
                    const std::string& detail) {
    for (const Dim& dim : shape) {
        validate_dim(dim, node, detail);
    }
}

std::int64_t checked_add(std::int64_t lhs, std::int64_t rhs,
                         const std::string& context) {
    if ((rhs > 0 && lhs > std::numeric_limits<std::int64_t>::max() - rhs) ||
        (rhs < 0 && lhs < std::numeric_limits<std::int64_t>::min() - rhs)) {
        throw GraphError(context + " overflows int64");
    }
    return lhs + rhs;
}

std::int64_t checked_mul(std::int64_t lhs, std::int64_t rhs,
                         const std::string& context) {
    if (lhs == 0 || rhs == 0) {
        return 0;
    }
    if (lhs == -1 && rhs == std::numeric_limits<std::int64_t>::min()) {
        throw GraphError(context + " overflows int64");
    }
    if (rhs == -1 && lhs == std::numeric_limits<std::int64_t>::min()) {
        throw GraphError(context + " overflows int64");
    }
    if (lhs > 0) {
        if (rhs > 0) {
            if (lhs > std::numeric_limits<std::int64_t>::max() / rhs) {
                throw GraphError(context + " overflows int64");
            }
        } else if (rhs < std::numeric_limits<std::int64_t>::min() / lhs) {
            throw GraphError(context + " overflows int64");
        }
    } else if (lhs < 0) {
        if (rhs > 0) {
            if (lhs < std::numeric_limits<std::int64_t>::min() / rhs) {
                throw GraphError(context + " overflows int64");
            }
        } else if (rhs < 0 &&
                   lhs < std::numeric_limits<std::int64_t>::max() / rhs) {
            throw GraphError(context + " overflows int64");
        }
    }
    return lhs * rhs;
}

bool equal_dimension(const Dim& lhs, const Dim& rhs, const Node& node,
                     const std::string& detail) {
    if (lhs == rhs) {
        return true;
    }
    throw GraphError(dim_context(
        node, detail + ": dimension " + lhs.to_string() + " conflicts with " +
                  rhs.to_string()));
}

Dim compute_conv_dim(const Node& node, const Dim& input_dim,
                     std::int64_t pad_begin, std::int64_t pad_end,
                     std::int64_t kernel, std::int64_t stride,
                     std::int64_t dilation, const std::string& axis_name) {
    const std::int64_t effective =
        checked_mul(dilation, kernel - 1, node_label(node) + " Conv2D dilation");
    const std::int64_t window = checked_add(effective, 1, node_label(node));

    if (!input_dim.is_constant()) {
        if (stride == 1 && window == 1 &&
            checked_add(pad_begin, pad_end, node_label(node)) == 0) {
            return input_dim;
        }
        throw GraphError(dim_context(
            node, "cannot represent symbolic Conv2D output " + axis_name +
                      " for input " + input_dim.to_string() +
                      " with kernel=" + std::to_string(kernel) +
                      ", stride=" + std::to_string(stride) +
                      ", padding=" + std::to_string(pad_begin) + "/" +
                      std::to_string(pad_end) +
                      ", dilation=" + std::to_string(dilation)));
    }

    const std::int64_t padded =
        checked_add(checked_add(input_dim.value, pad_begin, node_label(node)),
                    pad_end, node_label(node));
    const std::int64_t numerator =
        checked_add(padded, -window, node_label(node));
    if (numerator < 0) {
        throw GraphError(dim_context(
            node, "Conv2D window is larger than padded input along " + axis_name));
    }
    return Dim::constant(numerator / stride + 1);
}

void validate_conv_attrs(const Node& node) {
    const Conv2DAttrs& attrs = node.conv;
    if (attrs.kernel.size() != 2U) {
        throw GraphError(node_label(node) + ": Conv2D kernel must have 2 values");
    }
    if (attrs.stride.size() != 2U) {
        throw GraphError(node_label(node) + ": Conv2D stride must have 2 values");
    }
    if (attrs.dilation.size() != 2U) {
        throw GraphError(node_label(node) +
                         ": Conv2D dilation must have 2 values");
    }
    if (attrs.padding.size() != 2U && attrs.padding.size() != 4U) {
        throw GraphError(node_label(node) +
                         ": Conv2D padding must have 2 or 4 values");
    }
    for (std::int64_t value : attrs.kernel) {
        if (value <= 0) {
            throw GraphError(node_label(node) +
                             ": Conv2D kernel values must be positive");
        }
    }
    for (std::int64_t value : attrs.stride) {
        if (value <= 0) {
            throw GraphError(node_label(node) +
                             ": Conv2D stride values must be positive");
        }
    }
    for (std::int64_t value : attrs.dilation) {
        if (value <= 0) {
            throw GraphError(node_label(node) +
                             ": Conv2D dilation values must be positive");
        }
    }
    for (std::int64_t value : attrs.padding) {
        if (value < 0) {
            throw GraphError(node_label(node) +
                             ": Conv2D padding values must be non-negative");
        }
    }
}

void require_rank(const Node& node, const Shape& shape, std::size_t expected,
                  const std::string& detail) {
    if (shape.size() != expected) {
        throw GraphError(dim_context(
            node, detail + ": expected rank " + std::to_string(expected) +
                      " but got " + std::to_string(shape.size())));
    }
}

struct SymProduct {
    std::int64_t constant = 1;
    std::map<std::string, std::int64_t> symbols;

    void multiply(const SymProduct& rhs_product, const std::string& context) {
        constant = checked_mul(constant, rhs_product.constant, context);
        if (constant == 0) {
            symbols.clear();
            return;
        }
        for (const auto& entry : rhs_product.symbols) {
            std::int64_t& exponent = symbols[entry.first];
            exponent = checked_add(exponent, entry.second, context);
        }
    }

    static SymProduct from_dim(const Dim& dim, const std::string& context) {
        SymProduct product;
        if (dim.is_constant()) {
            if (dim.value < 0) {
                throw GraphError(context + " has a negative dimension");
            }
            product.constant = dim.value;
        } else if (dim.is_symbol()) {
            product.constant = 1;
            product.symbols.emplace(dim.symbol, 1);
        } else {
            throw GraphError(context + " has an unresolved inferred dimension");
        }
        return product;
    }

    static SymProduct from_shape(const Shape& shape, const std::string& context) {
        SymProduct product;
        for (const Dim& dim : shape) {
            product.multiply(from_dim(dim, context), context);
        }
        return product;
    }

    bool equal_to(const SymProduct& rhs) const {
        return constant == rhs.constant && symbols == rhs.symbols;
    }

    SymProduct divide(const SymProduct& denominator,
                      const std::string& context) const {
        if (denominator.constant == 0) {
            throw GraphError(context + ": reshape divisor contains a zero dimension");
        }
        if (constant % denominator.constant != 0) {
            throw GraphError(context +
                             ": element counts are not exactly divisible");
        }
        SymProduct result;
        result.constant = constant / denominator.constant;
        result.symbols = symbols;
        for (const auto& entry : denominator.symbols) {
            auto found = result.symbols.find(entry.first);
            if (found == result.symbols.end()) {
                throw GraphError(context +
                                 ": inferred dimension would contain an inverse symbol");
            }
            found->second -= entry.second;
            if (found->second < 0) {
                throw GraphError(context +
                                 ": inferred dimension would contain an inverse symbol");
            }
            if (found->second == 0) {
                result.symbols.erase(found);
            }
        }
        return result;
    }

    Dim to_single_dim(const std::string& context) const {
        if (symbols.empty()) {
            return Dim::constant(constant);
        }
        if (symbols.size() == 1U && constant == 1) {
            const auto& entry = *symbols.begin();
            if (entry.second == 1) {
                return Dim::symbolic(entry.first);
            }
        }
        throw GraphError(
            context +
            ": inferred dimension cannot be represented as one constant or symbol");
    }
};

void validate_float_attribute(double value, const Node& node,
                              const std::string& detail) {
    if (!std::isfinite(value)) {
        throw GraphError(dim_context(node, detail + " must be finite"));
    }
}

void infer_reshape(const Graph& graph, Node& node) {
    require_arity(node, {1U});
    const Node& input = input_node(graph, node, 0);
    if (node.reshape_shape.empty() && input.shape.empty()) {
        node.shape.clear();
        node.dtype = input.dtype;
        return;
    }

    Shape target = node.reshape_shape;
    std::size_t infer_index = target.size();
    for (std::size_t index = 0; index < target.size(); ++index) {
        Dim& dim = target[index];
        if (dim.is_infer()) {
            if (infer_index != target.size()) {
                throw GraphError(node_label(node) +
                                 ": Reshape has more than one inferred dimension");
            }
            infer_index = index;
            continue;
        }
        if (dim.is_constant() && dim.value == -1) {
            if (infer_index != target.size()) {
                throw GraphError(node_label(node) +
                                 ": Reshape has more than one inferred dimension");
            }
            dim = Dim::infer();
            infer_index = index;
            continue;
        }
        if (dim.is_constant() && dim.value == 0) {
            if (index >= input.shape.size()) {
                throw GraphError(
                    node_label(node) +
                    ": Reshape 0 at axis " + std::to_string(index) +
                    " does not correspond to an input axis");
            }
            dim = input.shape[index];
            continue;
        }
        validate_dim(dim, node, "Reshape target");
    }

    const std::string context = node_label(node) + " element count";
    const SymProduct input_product = SymProduct::from_shape(input.shape, context);

    if (infer_index != target.size()) {
        SymProduct divisor;
        for (std::size_t index = 0; index < target.size(); ++index) {
            if (index == infer_index) {
                continue;
            }
            divisor.multiply(SymProduct::from_dim(target[index], context),
                             context);
        }
        if (input_product.constant == 0) {
            throw GraphError(
                node_label(node) +
                ": cannot infer -1 when the input element count is zero");
        }
        const SymProduct inferred = input_product.divide(divisor, context);
        target[infer_index] = inferred.to_single_dim(context);
    } else {
        const SymProduct full_target_product =
            SymProduct::from_shape(target, context);
        if (!input_product.equal_to(full_target_product)) {
            throw GraphError(
                node_label(node) +
                ": Reshape element count is incompatible: input " +
                shape_to_string(input.shape) + " vs target " +
                shape_to_string(target));
        }
    }

    validate_shape(target, node, "Reshape output");
    node.shape = std::move(target);
    node.dtype = input.dtype;
}

}  // namespace

Shape ShapeInference::broadcast_shape(const Shape& lhs, const Shape& rhs) {
    const std::size_t rank = std::max(lhs.size(), rhs.size());
    Shape result;
    result.reserve(rank);

    for (std::size_t output_axis = 0; output_axis < rank; ++output_axis) {
        const std::size_t lhs_offset = rank - lhs.size();
        const std::size_t rhs_offset = rank - rhs.size();
        const Dim one = Dim::constant(1);
        const Dim& lhs_dim =
            output_axis < lhs_offset ? one : lhs[output_axis - lhs_offset];
        const Dim& rhs_dim =
            output_axis < rhs_offset ? one : rhs[output_axis - rhs_offset];

        if (lhs_dim.is_infer() || rhs_dim.is_infer()) {
            throw GraphError("broadcast encounters unresolved inferred dimension");
        }
        if (lhs_dim.is_constant() && lhs_dim.value < 0) {
            throw GraphError("broadcast input has a negative dimension");
        }
        if (rhs_dim.is_constant() && rhs_dim.value < 0) {
            throw GraphError("broadcast input has a negative dimension");
        }

        if (lhs_dim.is_constant() && lhs_dim.value == 1) {
            result.push_back(rhs_dim);
        } else if (rhs_dim.is_constant() && rhs_dim.value == 1) {
            result.push_back(lhs_dim);
        } else if (lhs_dim == rhs_dim) {
            result.push_back(lhs_dim);
        } else {
            throw GraphError(
                "broadcast dimension conflict at axis " +
                std::to_string(output_axis) + ": " + lhs_dim.to_string() +
                " vs " + rhs_dim.to_string());
        }
    }
    return result;
}

Shape ShapeInference::conv2d_output_shape(const Shape& input_shape,
                                          const Shape& weight_shape,
                                          const Conv2DAttrs& attrs) {
    if (input_shape.size() != 4U) {
        throw GraphError("Conv2D input must have rank 4 (NCHW)");
    }
    if (weight_shape.size() != 4U) {
        throw GraphError("Conv2D weight must have rank 4 (OIHW)");
    }

    Node validation_node;
    validation_node.name = "<conv2d_output_shape>";
    validation_node.op = OpType::Conv2D;
    validation_node.conv = attrs;
    validate_conv_attrs(validation_node);

    const std::int64_t kernel_h = attrs.kernel[0];
    const std::int64_t kernel_w = attrs.kernel[1];
    if (!weight_shape[2].is_constant() || !weight_shape[3].is_constant()) {
        throw GraphError("Conv2D static inference requires constant kernel extents");
    }
    if (weight_shape[2].value != kernel_h ||
        weight_shape[3].value != kernel_w) {
        throw GraphError("Conv2D kernel attribute does not match weight shape " +
                         shape_to_string(weight_shape));
    }

    const std::int64_t pad_top =
        attrs.padding.size() == 2U ? attrs.padding[0] : attrs.padding[0];
    const std::int64_t pad_bottom =
        attrs.padding.size() == 2U ? attrs.padding[0] : attrs.padding[2];
    const std::int64_t pad_left =
        attrs.padding.size() == 2U ? attrs.padding[1] : attrs.padding[1];
    const std::int64_t pad_right =
        attrs.padding.size() == 2U ? attrs.padding[1] : attrs.padding[3];

    const Dim output_h = compute_conv_dim(
        validation_node, input_shape[2], pad_top, pad_bottom, kernel_h,
        attrs.stride[0], attrs.dilation[0], "H");
    const Dim output_w = compute_conv_dim(
        validation_node, input_shape[3], pad_left, pad_right, kernel_w,
        attrs.stride[1], attrs.dilation[1], "W");

    if (input_shape[1] != weight_shape[1]) {
        throw GraphError(
            "Conv2D channel conflict: input has " + input_shape[1].to_string() +
            ", weight expects " + weight_shape[1].to_string());
    }

    return Shape{input_shape[0], weight_shape[0], output_h, output_w};
}

Shape ShapeInference::matmul_shape(const Shape& lhs, const Shape& rhs) {
    if (lhs.empty() || rhs.empty()) {
        throw GraphError("MatMul does not support scalar operands");
    }

    const bool lhs_vector = lhs.size() == 1U;
    const bool rhs_vector = rhs.size() == 1U;

    Shape lhs_batch;
    Shape rhs_batch;
    Dim lhs_rows = Dim::constant(1);
    Dim rhs_cols = Dim::constant(1);
    Dim lhs_contract;
    Dim rhs_contract;

    if (lhs_vector) {
        lhs_contract = lhs[0];
    } else {
        lhs_batch.assign(lhs.begin(), lhs.end() - 2);
        lhs_rows = lhs[lhs.size() - 2];
        lhs_contract = lhs.back();
    }

    if (rhs_vector) {
        rhs_contract = rhs[0];
    } else {
        rhs_batch.assign(rhs.begin(), rhs.end() - 2);
        rhs_contract = rhs[rhs.size() - 2];
        rhs_cols = rhs.back();
    }

    if (!(lhs_contract == rhs_contract)) {
        throw GraphError("MatMul contraction dimension conflict: " +
                         lhs_contract.to_string() + " vs " +
                         rhs_contract.to_string());
    }

    Shape output_batch = ShapeInference::broadcast_shape(lhs_batch, rhs_batch);
    Shape result = output_batch;
    result.push_back(lhs_rows);
    result.push_back(rhs_cols);

    if (lhs_vector && !result.empty()) {
        result.erase(result.begin() +
                     static_cast<std::ptrdiff_t>(output_batch.size()));
    }
    if (rhs_vector && !result.empty()) {
        result.pop_back();
    }
    return result;
}

Shape ShapeInference::transpose_shape(
    const Shape& input_shape, const std::vector<std::int64_t>& perm) {
    if (perm.size() != input_shape.size()) {
        throw GraphError("Transpose permutation rank mismatch: shape has " +
                         std::to_string(input_shape.size()) + " axes, perm has " +
                         std::to_string(perm.size()));
    }

    std::set<std::size_t> seen;
    Shape result;
    result.reserve(perm.size());
    for (std::int64_t axis : perm) {
        if (axis < 0 ||
            static_cast<std::size_t>(axis) >= input_shape.size()) {
            throw GraphError("Transpose permutation axis " + std::to_string(axis) +
                             " is out of range");
        }
        const std::size_t index = static_cast<std::size_t>(axis);
        if (!seen.insert(index).second) {
            throw GraphError("Transpose permutation repeats axis " +
                             std::to_string(axis));
        }
        result.push_back(input_shape[index]);
    }
    return result;
}

void ShapeInference::infer(Graph& graph) {
    const std::vector<NodeId> order = graph.topological_order();

    for (NodeId id : order) {
        Node& node = graph.node(id);

        if (node.op == OpType::Input) {
            validate_shape(node.shape, node, "Input shape");
            continue;
        }
        if (node.op == OpType::Constant) {
            validate_shape(node.shape, node, "Constant shape");
            if (!node.shape.empty()) {
                std::size_t expected = 1;
                for (const Dim& dim : node.shape) {
                    if (!dim.is_constant()) {
                        throw GraphError(node_label(node) +
                                         " must have a concrete constant shape");
                    }
                    const std::size_t extent =
                        static_cast<std::size_t>(dim.value);
                    if (extent != 0 &&
                        expected > std::numeric_limits<std::size_t>::max() /
                                       extent) {
                        throw GraphError(node_label(node) +
                                         " element count overflows size_t");
                    }
                    expected *= extent;
                }
                if (node.values.size() != expected) {
                    throw GraphError(node_label(node) +
                                     " data length does not match shape");
                }
            } else if (node.values.size() != 1U) {
                throw GraphError(node_label(node) +
                                 " scalar constant must contain one value");
            }
            continue;
        }

        switch (node.op) {
            case OpType::Add:
            case OpType::Mul: {
                require_arity(node, {2U});
                const Node& lhs = input_node(graph, node, 0);
                const Node& rhs = input_node(graph, node, 1);
                require_same_dtype(node, lhs.dtype, rhs.dtype, "operand dtype");
                node.dtype = lhs.dtype;
                node.shape = broadcast_shape(lhs.shape, rhs.shape);
                break;
            }
            case OpType::Conv2D: {
                require_arity(node, {2U, 3U});
                validate_conv_attrs(node);
                const Node& input = input_node(graph, node, 0);
                const Node& weight = input_node(graph, node, 1);
                require_same_dtype(node, input.dtype, weight.dtype, "weight dtype");
                if (node.inputs.size() == 3U) {
                    const Node& bias = input_node(graph, node, 2);
                    require_same_dtype(node, input.dtype, bias.dtype,
                                       "bias dtype");
                    require_rank(node, bias.shape, 1U, "Conv2D bias");
                    require_rank(node, input.shape, 4U, "Conv2D input");
                    require_rank(node, weight.shape, 4U, "Conv2D weight");
                    equal_dimension(weight.shape[0], bias.shape[0], node,
                                    "Conv2D bias channels");
                }
                node.dtype = input.dtype;
                node.shape = conv2d_output_shape(input.shape, weight.shape,
                                                 node.conv);
                break;
            }
            case OpType::BatchNorm: {
                require_arity(node, {5U});
                const Node& input = input_node(graph, node, 0);
                if (input.shape.size() < 2U) {
                    throw GraphError(node_label(node) +
                                     " input must have rank at least 2");
                }
                if (!std::isfinite(node.epsilon) || node.epsilon <= 0.0) {
                    throw GraphError(node_label(node) +
                                     " epsilon must be finite and positive");
                }
                for (std::size_t index = 1; index < 5U; ++index) {
                    const Node& parameter = input_node(graph, node, index);
                    require_same_dtype(node, input.dtype, parameter.dtype,
                                       "BatchNorm parameter dtype");
                    require_rank(node, parameter.shape, 1U,
                                 "BatchNorm parameter");
                    equal_dimension(input.shape[1], parameter.shape[0], node,
                                    "BatchNorm channel dimension");
                }
                node.dtype = input.dtype;
                node.shape = input.shape;
                break;
            }
            case OpType::MatMul: {
                require_arity(node, {2U});
                const Node& lhs = input_node(graph, node, 0);
                const Node& rhs = input_node(graph, node, 1);
                require_same_dtype(node, lhs.dtype, rhs.dtype, "operand dtype");
                node.dtype = lhs.dtype;
                node.shape = matmul_shape(lhs.shape, rhs.shape);
                break;
            }
            case OpType::Gemm:
            case OpType::FusedGemm: {
                require_arity(node, {3U});
                const Node& lhs = input_node(graph, node, 0);
                const Node& rhs = input_node(graph, node, 1);
                const Node& bias = input_node(graph, node, 2);
                require_same_dtype(node, lhs.dtype, rhs.dtype, "operand dtype");
                require_same_dtype(node, lhs.dtype, bias.dtype, "bias dtype");
                require_rank(node, lhs.shape, 2U, "Gemm A");
                require_rank(node, rhs.shape, 2U, "Gemm B");

                Dim rows = node.gemm.trans_a ? lhs.shape[1] : lhs.shape[0];
                Dim contract_a =
                    node.gemm.trans_a ? lhs.shape[0] : lhs.shape[1];
                Dim contract_b =
                    node.gemm.trans_b ? rhs.shape[1] : rhs.shape[0];
                Dim cols = node.gemm.trans_b ? rhs.shape[0] : rhs.shape[1];
                if (!(contract_a == contract_b)) {
                    throw GraphError(node_label(node) +
                                     ": Gemm contraction conflict " +
                                     contract_a.to_string() + " vs " +
                                     contract_b.to_string());
                }
                if (bias.shape.size() > 2U) {
                    throw GraphError(node_label(node) +
                                     ": Gemm bias must have rank <= 2");
                }
                Shape gemm_output{rows, cols};
                Shape bias_broadcast = broadcast_shape(gemm_output, bias.shape);
                if (!shape_equal(bias_broadcast, gemm_output)) {
                    throw GraphError(node_label(node) +
                                     ": Gemm bias is not broadcastable to " +
                                     shape_to_string(gemm_output));
                }
                validate_float_attribute(node.gemm.alpha, node, "Gemm alpha");
                validate_float_attribute(node.gemm.beta, node, "Gemm beta");
                node.dtype = lhs.dtype;
                node.shape = gemm_output;
                break;
            }
            case OpType::Reshape:
                infer_reshape(graph, node);
                break;
            case OpType::Transpose: {
                require_arity(node, {1U});
                const Node& input = input_node(graph, node, 0);
                node.dtype = input.dtype;
                node.shape = transpose_shape(input.shape, node.perm);
                break;
            }
            case OpType::Concat: {
                if (node.inputs.empty()) {
                    throw GraphError(node_label(node) +
                                     ": Concat needs at least one input");
                }

                const Node& first = input_node(graph, node, 0);
                if (node.concat_axis < 0 ||
                    static_cast<std::size_t>(node.concat_axis) >=
                        first.shape.size()) {
                    throw GraphError(node_label(node) +
                                     ": Concat axis is out of range");
                }
                const std::size_t axis =
                    static_cast<std::size_t>(node.concat_axis);
                Shape output = first.shape;

                for (std::size_t index = 1; index < node.inputs.size(); ++index) {
                    const Node& part = input_node(graph, node, index);
                    require_same_dtype(node, first.dtype, part.dtype,
                                       "Concat input dtype");
                    if (part.shape.size() != first.shape.size()) {
                        throw GraphError(node_label(node) +
                                         ": Concat input rank mismatch");
                    }
                    for (std::size_t dim_index = 0;
                         dim_index < first.shape.size(); ++dim_index) {
                        if (dim_index == axis) {
                            continue;
                        }
                        equal_dimension(first.shape[dim_index],
                                        part.shape[dim_index], node,
                                        "Concat non-axis dimension");
                    }
                }

                bool all_axis_constant = true;
                for (const NodeId input_id : node.inputs) {
                    const Node& part = graph.node(input_id);
                    if (!part.shape[axis].is_constant()) {
                        all_axis_constant = false;
                        break;
                    }
                }
                if (all_axis_constant) {
                    std::int64_t total = 0;
                    for (const NodeId input_id : node.inputs) {
                        total = checked_add(total,
                                            graph.node(input_id).shape[axis].value,
                                            node_label(node) + " axis length");
                    }
                    output[axis] = Dim::constant(total);
                } else {
                    // A symbolic length plus non-zero constants is not
                    // representable by the simple symbolic-dimension model.
                    const Dim* symbolic = nullptr;
                    bool representable = true;
                    for (const NodeId input_id : node.inputs) {
                        const Dim& dim = graph.node(input_id).shape[axis];
                        if (dim.is_symbol()) {
                            if (symbolic != nullptr && *symbolic != dim) {
                                representable = false;
                            } else if (symbolic == nullptr) {
                                symbolic = &dim;
                            }
                        } else if (dim.is_constant()) {
                            if (dim.value != 0) {
                                representable = false;
                            }
                        } else {
                            representable = false;
                        }
                    }
                    if (!representable || symbolic == nullptr) {
                        throw GraphError(
                            node_label(node) +
                            ": symbolic Concat length cannot be represented as "
                            "one dimension");
                    }
                    output[axis] = *symbolic;
                }

                node.dtype = first.dtype;
                node.shape = std::move(output);
                break;
            }
            case OpType::Relu:
            case OpType::Sigmoid:
            case OpType::Tanh:
            case OpType::Identity: {
                require_arity(node, {1U});
                const Node& input = input_node(graph, node, 0);
                node.dtype = input.dtype;
                node.shape = input.shape;
                break;
            }
            case OpType::Input:
            case OpType::Constant:
                break;
        }

        validate_shape(node.shape, node,
                       std::string(op_name(node.op)) + " output shape");
        if (node.dtype != DType::Float32 && node.dtype != DType::Float64) {
            throw GraphError(node_label(node) + ": unsupported dtype");
        }
    }
}

}  // namespace graphopt
