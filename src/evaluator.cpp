#include "graphopt/evaluator.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <map>
#include <sstream>
#include <utility>
#include <vector>

#include "graphopt/shape_inference.hpp"

namespace graphopt {
namespace {

std::string node_label(const Node& node) {
    return std::string(op_name(node.op)) + "('" + node.name + "')";
}

std::size_t checked_numel(const Shape& shape, const std::string& context) {
    if (shape.empty()) {
        return 1;
    }
    std::size_t result = 1;
    for (const Dim& dim : shape) {
        if (!dim.is_constant()) {
            throw GraphError(context + ": shape must be concrete, got " +
                             shape_to_string(shape));
        }
        if (dim.value < 0) {
            throw GraphError(context + ": negative shape dimension");
        }
        const std::size_t extent = static_cast<std::size_t>(dim.value);
        if (extent != 0 &&
            result > std::numeric_limits<std::size_t>::max() / extent) {
            throw GraphError(context + ": element count overflows size_t");
        }
        result *= extent;
    }
    return result;
}

void validate_tensor(const Tensor& tensor, const std::string& context) {
    const std::size_t expected = checked_numel(tensor.shape, context);
    if (tensor.data.size() != expected) {
        throw GraphError(context + ": data length " +
                         std::to_string(tensor.data.size()) +
                         " does not match element count " +
                         std::to_string(expected));
    }
}

Tensor make_constant_node_tensor(const Node& node) {
    Tensor tensor;
    tensor.dtype = node.dtype;
    tensor.shape = node.shape;
    tensor.data = node.values;
    validate_tensor(tensor, node_label(node));
    return tensor;
}

std::vector<std::size_t> coordinates(std::size_t linear,
                                     const Shape& shape) {
    std::vector<std::size_t> result(shape.size(), 0);
    for (std::size_t reverse = shape.size(); reverse > 0; --reverse) {
        const std::size_t axis = reverse - 1;
        const std::size_t extent =
            static_cast<std::size_t>(shape[axis].value);
        if (extent == 0) {
            throw GraphError("cannot index a zero-extent dimension");
        }
        result[axis] = linear % extent;
        linear /= extent;
    }
    return result;
}

std::size_t broadcast_offset(const Shape& input_shape,
                             const Shape& output_shape,
                             const std::vector<std::size_t>& output_coordinates) {
    if (input_shape.size() > output_shape.size()) {
        throw GraphError("broadcast input rank exceeds output rank");
    }
    std::size_t offset = 0;
    const std::size_t rank_offset = output_shape.size() - input_shape.size();
    for (std::size_t axis = 0; axis < input_shape.size(); ++axis) {
        const std::size_t extent =
            static_cast<std::size_t>(input_shape[axis].value);
        const std::size_t coordinate =
            extent == 1 ? 0 : output_coordinates[rank_offset + axis];
        if (coordinate >= extent) {
            throw GraphError("broadcast coordinate exceeds input extent");
        }
        offset = offset * extent + coordinate;
    }
    return offset;
}

std::size_t batch_offset(const Shape& input_batch,
                         const Shape& output_batch,
                         const std::vector<std::size_t>& batch_coordinates) {
    if (input_batch.size() > output_batch.size()) {
        throw GraphError("batch rank exceeds output batch rank");
    }
    std::size_t offset = 0;
    const std::size_t rank_offset =
        output_batch.size() - input_batch.size();
    for (std::size_t axis = 0; axis < input_batch.size(); ++axis) {
        const std::size_t extent =
            static_cast<std::size_t>(input_batch[axis].value);
        const std::size_t coordinate =
            extent == 1 ? 0 : batch_coordinates[rank_offset + axis];
        if (coordinate >= extent) {
            throw GraphError("batch coordinate exceeds input extent");
        }
        offset = offset * extent + coordinate;
    }
    return offset;
}

std::vector<std::size_t> row_major_strides(const Shape& shape) {
    std::vector<std::size_t> strides(shape.size(), 1);
    std::size_t stride = 1;
    for (std::size_t reverse = shape.size(); reverse > 0; --reverse) {
        const std::size_t axis = reverse - 1;
        strides[axis] = stride;
        stride *= static_cast<std::size_t>(shape[axis].value);
    }
    return strides;
}

double apply_activation(double value, Activation activation) {
    switch (activation) {
        case Activation::None:
            return value;
        case Activation::Relu:
            return value > 0.0 ? value : 0.0;
        case Activation::Sigmoid:
            return 1.0 / (1.0 + std::exp(-value));
        case Activation::Tanh:
            return std::tanh(value);
    }
    return value;
}

void apply_activation_tensor(Tensor& tensor, Activation activation) {
    if (activation == Activation::None) {
        return;
    }
    for (double& value : tensor.data) {
        value = apply_activation(value, activation);
    }
}

Tensor eval_binary(const Node& node, const Tensor& lhs, const Tensor& rhs,
                   bool multiply) {
    if (lhs.dtype != rhs.dtype) {
        throw GraphError(node_label(node) + ": operand dtype mismatch");
    }
    validate_tensor(lhs, node_label(node) + " lhs");
    validate_tensor(rhs, node_label(node) + " rhs");

    Tensor output;
    output.dtype = lhs.dtype;
    output.shape = ShapeInference::broadcast_shape(lhs.shape, rhs.shape);
    output.data.resize(checked_numel(output.shape, node_label(node)));

    for (std::size_t linear = 0; linear < output.data.size(); ++linear) {
        const std::vector<std::size_t> output_coordinates =
            coordinates(linear, output.shape);
        const std::size_t lhs_offset =
            broadcast_offset(lhs.shape, output.shape, output_coordinates);
        const std::size_t rhs_offset =
            broadcast_offset(rhs.shape, output.shape, output_coordinates);
        output.data[linear] =
            multiply ? lhs.data[lhs_offset] * rhs.data[rhs_offset]
                     : lhs.data[lhs_offset] + rhs.data[rhs_offset];
    }
    return output;
}

Tensor eval_conv2d(const Node& node, const Tensor& input,
                   const Tensor& weight, const Tensor* bias) {
    validate_tensor(input, node_label(node) + " input");
    validate_tensor(weight, node_label(node) + " weight");
    if (input.dtype != weight.dtype || (bias != nullptr && bias->dtype != input.dtype)) {
        throw GraphError(node_label(node) + ": Conv2D dtype mismatch");
    }
    if (input.shape.size() != 4U || weight.shape.size() != 4U) {
        throw GraphError(node_label(node) +
                         ": Conv2D input and weight must be rank 4");
    }

    const Shape output_shape =
        ShapeInference::conv2d_output_shape(input.shape, weight.shape,
                                            node.conv);
    if (bias != nullptr) {
        if (bias->shape.size() != 1U ||
            bias->shape[0].value != weight.shape[0].value ||
            bias->data.size() != static_cast<std::size_t>(weight.shape[0].value)) {
            throw GraphError(node_label(node) + ": invalid Conv2D bias shape");
        }
        validate_tensor(*bias, node_label(node) + " bias");
    }

    const std::size_t batch =
        static_cast<std::size_t>(input.shape[0].value);
    const std::size_t input_channels =
        static_cast<std::size_t>(input.shape[1].value);
    const std::size_t input_height =
        static_cast<std::size_t>(input.shape[2].value);
    const std::size_t input_width =
        static_cast<std::size_t>(input.shape[3].value);
    const std::size_t output_channels =
        static_cast<std::size_t>(weight.shape[0].value);
    const std::size_t weight_channels =
        static_cast<std::size_t>(weight.shape[1].value);
    const std::size_t kernel_height =
        static_cast<std::size_t>(weight.shape[2].value);
    const std::size_t kernel_width =
        static_cast<std::size_t>(weight.shape[3].value);
    const std::size_t output_height =
        static_cast<std::size_t>(output_shape[2].value);
    const std::size_t output_width =
        static_cast<std::size_t>(output_shape[3].value);
    if (input_channels != weight_channels) {
        throw GraphError(node_label(node) + ": Conv2D channel mismatch");
    }

    const std::int64_t stride_h = node.conv.stride[0];
    const std::int64_t stride_w = node.conv.stride[1];
    const std::int64_t dilation_h = node.conv.dilation[0];
    const std::int64_t dilation_w = node.conv.dilation[1];
    const std::int64_t pad_top = node.conv.padding[0];
    const std::int64_t pad_left = node.conv.padding[1];
    const std::int64_t pad_bottom =
        node.conv.padding.size() == 2U ? node.conv.padding[0]
                                       : node.conv.padding[2];
    const std::int64_t pad_right =
        node.conv.padding.size() == 2U ? node.conv.padding[1]
                                       : node.conv.padding[3];
    static_cast<void>(pad_bottom);
    static_cast<void>(pad_right);

    Tensor output;
    output.dtype = input.dtype;
    output.shape = output_shape;
    output.data.assign(checked_numel(output_shape, node_label(node)), 0.0);

    for (std::size_t n = 0; n < batch; ++n) {
        for (std::size_t o = 0; o < output_channels; ++o) {
            for (std::size_t oh = 0; oh < output_height; ++oh) {
                for (std::size_t ow = 0; ow < output_width; ++ow) {
                    double sum = bias == nullptr
                                     ? 0.0
                                     : bias->data[o];
                    for (std::size_t c = 0; c < input_channels; ++c) {
                        for (std::size_t kh = 0; kh < kernel_height; ++kh) {
                            for (std::size_t kw = 0; kw < kernel_width; ++kw) {
                                const std::int64_t ih =
                                    static_cast<std::int64_t>(oh) * stride_h -
                                    pad_top +
                                    static_cast<std::int64_t>(kh) * dilation_h;
                                const std::int64_t iw =
                                    static_cast<std::int64_t>(ow) * stride_w -
                                    pad_left +
                                    static_cast<std::int64_t>(kw) * dilation_w;
                                if (ih < 0 || iw < 0 ||
                                    ih >= static_cast<std::int64_t>(input_height) ||
                                    iw >= static_cast<std::int64_t>(input_width)) {
                                    continue;
                                }
                                const std::size_t input_offset =
                                    ((n * input_channels + c) * input_height +
                                     static_cast<std::size_t>(ih)) *
                                        input_width +
                                    static_cast<std::size_t>(iw);
                                const std::size_t weight_offset =
                                    ((o * input_channels + c) * kernel_height + kh) *
                                        kernel_width +
                                    kw;
                                sum += input.data[input_offset] *
                                       weight.data[weight_offset];
                            }
                        }
                    }
                    const std::size_t output_offset =
                        ((n * output_channels + o) * output_height + oh) *
                            output_width +
                        ow;
                    output.data[output_offset] = sum;
                }
            }
        }
    }
    return output;
}

Tensor eval_batch_norm(const Node& node, const Tensor& input,
                       const Tensor& scale, const Tensor& bias,
                       const Tensor& mean, const Tensor& variance) {
    validate_tensor(input, node_label(node) + " input");
    validate_tensor(scale, node_label(node) + " scale");
    validate_tensor(bias, node_label(node) + " bias");
    validate_tensor(mean, node_label(node) + " mean");
    validate_tensor(variance, node_label(node) + " variance");
    if (input.dtype != scale.dtype || input.dtype != bias.dtype ||
        input.dtype != mean.dtype || input.dtype != variance.dtype) {
        throw GraphError(node_label(node) + ": BatchNorm dtype mismatch");
    }
    if (input.shape.size() < 2U) {
        throw GraphError(node_label(node) +
                         ": BatchNorm input must have rank at least 2");
    }
    for (const Tensor* parameter : {&scale, &bias, &mean, &variance}) {
        if (parameter->shape.size() != 1U) {
            throw GraphError(node_label(node) +
                             ": BatchNorm parameters must be rank 1");
        }
    }
    const std::size_t channels =
        static_cast<std::size_t>(input.shape[1].value);
    for (const Tensor* parameter : {&scale, &bias, &mean, &variance}) {
        if (parameter->data.size() != channels) {
            throw GraphError(node_label(node) +
                             ": BatchNorm parameter length mismatch");
        }
    }
    if (!std::isfinite(node.epsilon) || node.epsilon <= 0.0) {
        throw GraphError(node_label(node) +
                         ": BatchNorm epsilon must be finite and positive");
    }

    std::size_t spatial = 1;
    for (std::size_t axis = 2; axis < input.shape.size(); ++axis) {
        spatial *= static_cast<std::size_t>(input.shape[axis].value);
    }

    Tensor output;
    output.dtype = input.dtype;
    output.shape = input.shape;
    output.data.resize(input.data.size());
    for (std::size_t linear = 0; linear < input.data.size(); ++linear) {
        const std::size_t channel = (linear / spatial) % channels;
        const double normalized =
            (input.data[linear] - mean.data[channel]) *
                scale.data[channel] /
                std::sqrt(variance.data[channel] + node.epsilon) +
            bias.data[channel];
        output.data[linear] = normalized;
    }
    return output;
}

Tensor eval_matmul(const Node& node, const Tensor& lhs, const Tensor& rhs) {
    validate_tensor(lhs, node_label(node) + " lhs");
    validate_tensor(rhs, node_label(node) + " rhs");
    if (lhs.dtype != rhs.dtype) {
        throw GraphError(node_label(node) + ": MatMul dtype mismatch");
    }
    if (lhs.shape.empty() || rhs.shape.empty()) {
        throw GraphError(node_label(node) +
                         ": MatMul does not support scalar operands");
    }

    const bool lhs_vector = lhs.shape.size() == 1U;
    const bool rhs_vector = rhs.shape.size() == 1U;
    Shape lhs_batch;
    Shape rhs_batch;
    std::size_t lhs_rows = 1;
    std::size_t rhs_cols = 1;
    std::size_t contract = 0;

    if (lhs_vector) {
        contract = static_cast<std::size_t>(lhs.shape[0].value);
    } else {
        lhs_batch.assign(lhs.shape.begin(), lhs.shape.end() - 2);
        lhs_rows = static_cast<std::size_t>(lhs.shape[lhs.shape.size() - 2].value);
        contract = static_cast<std::size_t>(lhs.shape.back().value);
    }
    if (rhs_vector) {
        const std::size_t rhs_contract =
            static_cast<std::size_t>(rhs.shape[0].value);
        if (rhs_contract != contract) {
            throw GraphError(node_label(node) +
                             ": MatMul contraction dimension mismatch");
        }
    } else {
        rhs_batch.assign(rhs.shape.begin(), rhs.shape.end() - 2);
        const std::size_t rhs_contract =
            static_cast<std::size_t>(rhs.shape[rhs.shape.size() - 2].value);
        if (rhs_contract != contract) {
            throw GraphError(node_label(node) +
                             ": MatMul contraction dimension mismatch");
        }
        rhs_cols = static_cast<std::size_t>(rhs.shape.back().value);
    }

    const Shape output_batch =
        ShapeInference::broadcast_shape(lhs_batch, rhs_batch);
    Shape output_shape = output_batch;
    output_shape.push_back(Dim::constant(static_cast<std::int64_t>(lhs_rows)));
    output_shape.push_back(Dim::constant(static_cast<std::int64_t>(rhs_cols)));
    if (lhs_vector && !output_shape.empty()) {
        output_shape.erase(
            output_shape.begin() +
            static_cast<std::ptrdiff_t>(output_batch.size()));
    }
    if (rhs_vector && !output_shape.empty()) {
        output_shape.pop_back();
    }

    Shape normalized_lhs = lhs_batch;
    normalized_lhs.push_back(Dim::constant(static_cast<std::int64_t>(lhs_rows)));
    normalized_lhs.push_back(Dim::constant(static_cast<std::int64_t>(contract)));
    Shape normalized_rhs = rhs_batch;
    normalized_rhs.push_back(Dim::constant(static_cast<std::int64_t>(contract)));
    normalized_rhs.push_back(Dim::constant(static_cast<std::int64_t>(rhs_cols)));

    Shape full_output = output_batch;
    full_output.push_back(Dim::constant(static_cast<std::int64_t>(lhs_rows)));
    full_output.push_back(Dim::constant(static_cast<std::int64_t>(rhs_cols)));
    const std::size_t full_numel = checked_numel(full_output, node_label(node));
    const std::size_t output_numel = checked_numel(output_shape, node_label(node));
    if (full_numel != output_numel) {
        throw GraphError(node_label(node) +
                         ": internal MatMul output shape mismatch");
    }

    const std::size_t lhs_matrix_size = lhs_rows * contract;
    const std::size_t rhs_matrix_size = contract * rhs_cols;

    Tensor output;
    output.dtype = lhs.dtype;
    output.shape = std::move(output_shape);
    output.data.resize(output_numel, 0.0);
    const std::size_t batch_rank = output_batch.size();
    for (std::size_t linear = 0; linear < full_numel; ++linear) {
        const std::vector<std::size_t> full_coordinates =
            coordinates(linear, full_output);
        std::vector<std::size_t> batch_coordinates(
            full_coordinates.begin(),
            full_coordinates.begin() + static_cast<std::ptrdiff_t>(batch_rank));
        const std::size_t row = full_coordinates[batch_rank];
        const std::size_t column = full_coordinates[batch_rank + 1U];
        const std::size_t lhs_batch_base =
            batch_offset(lhs_batch, output_batch, batch_coordinates);
        const std::size_t rhs_batch_base =
            batch_offset(rhs_batch, output_batch, batch_coordinates);
        double sum = 0.0;
        for (std::size_t inner = 0; inner < contract; ++inner) {
            const std::size_t lhs_offset =
                lhs_batch_base * lhs_matrix_size + row * contract + inner;
            const std::size_t rhs_offset =
                rhs_batch_base * rhs_matrix_size + inner * rhs_cols + column;
            sum += lhs.data[lhs_offset] * rhs.data[rhs_offset];
        }
        output.data[linear] = sum;
    }
    return output;
}

Tensor eval_gemm(const Node& node, const Tensor& lhs, const Tensor& rhs,
                 const Tensor& bias) {
    validate_tensor(lhs, node_label(node) + " A");
    validate_tensor(rhs, node_label(node) + " B");
    validate_tensor(bias, node_label(node) + " C");
    if (lhs.dtype != rhs.dtype || lhs.dtype != bias.dtype) {
        throw GraphError(node_label(node) + ": Gemm dtype mismatch");
    }
    if (lhs.shape.size() != 2U || rhs.shape.size() != 2U) {
        throw GraphError(node_label(node) + ": Gemm A/B must have rank 2");
    }
    if (bias.shape.size() > 2U) {
        throw GraphError(node_label(node) + ": Gemm C must have rank <= 2");
    }

    const std::size_t lhs_dim0 =
        static_cast<std::size_t>(lhs.shape[0].value);
    const std::size_t lhs_dim1 =
        static_cast<std::size_t>(lhs.shape[1].value);
    const std::size_t rhs_dim0 =
        static_cast<std::size_t>(rhs.shape[0].value);
    const std::size_t rhs_dim1 =
        static_cast<std::size_t>(rhs.shape[1].value);
    const std::size_t rows = node.gemm.trans_a ? lhs_dim1 : lhs_dim0;
    const std::size_t lhs_contract = node.gemm.trans_a ? lhs_dim0 : lhs_dim1;
    const std::size_t rhs_contract = node.gemm.trans_b ? rhs_dim1 : rhs_dim0;
    const std::size_t columns = node.gemm.trans_b ? rhs_dim0 : rhs_dim1;
    if (lhs_contract != rhs_contract) {
        throw GraphError(node_label(node) +
                         ": Gemm contraction dimension mismatch");
    }

    Shape output_shape{Dim::constant(static_cast<std::int64_t>(rows)),
                       Dim::constant(static_cast<std::int64_t>(columns))};
    if (!shape_equal(ShapeInference::broadcast_shape(output_shape, bias.shape),
                     output_shape)) {
        throw GraphError(node_label(node) +
                         ": Gemm C is not broadcastable to the output");
    }

    Tensor output;
    output.dtype = lhs.dtype;
    output.shape = output_shape;
    output.data.resize(rows * columns, 0.0);
    for (std::size_t row = 0; row < rows; ++row) {
        for (std::size_t column = 0; column < columns; ++column) {
            double sum = 0.0;
            for (std::size_t inner = 0; inner < lhs_contract; ++inner) {
                const std::size_t lhs_row =
                    node.gemm.trans_a ? inner : row;
                const std::size_t lhs_column =
                    node.gemm.trans_a ? row : inner;
                const std::size_t rhs_row =
                    node.gemm.trans_b ? column : inner;
                const std::size_t rhs_column =
                    node.gemm.trans_b ? inner : column;
                const std::size_t lhs_offset =
                    lhs_row * lhs_dim1 + lhs_column;
                const std::size_t rhs_offset =
                    rhs_row * rhs_dim1 + rhs_column;
                sum += lhs.data[lhs_offset] * rhs.data[rhs_offset];
            }

            const std::size_t output_offset = row * columns + column;
            const std::vector<std::size_t> output_coordinates{
                row, column};
            const std::size_t bias_offset =
                broadcast_offset(bias.shape, output_shape, output_coordinates);
            output.data[output_offset] =
                node.gemm.alpha * sum + node.gemm.beta * bias.data[bias_offset];
        }
    }
    apply_activation_tensor(output, node.gemm.activation);
    return output;
}

Tensor eval_reshape(const Node& node, const Tensor& input,
                    const Shape& static_input_shape) {
    validate_tensor(input, node_label(node) + " input");
    std::map<std::string, std::int64_t> symbol_values;
    const std::size_t common_rank =
        std::min(static_input_shape.size(), input.shape.size());
    for (std::size_t axis = 0; axis < common_rank; ++axis) {
        const Dim& static_dim = static_input_shape[axis];
        if (!static_dim.is_symbol()) {
            continue;
        }
        const std::int64_t actual =
            static_cast<std::int64_t>(input.shape[axis].value);
        const auto inserted = symbol_values.emplace(static_dim.symbol, actual);
        if (!inserted.second && inserted.first->second != actual) {
            throw GraphError(node_label(node) +
                             ": inconsistent runtime value for symbol '" +
                             static_dim.symbol + "'");
        }
    }

    Shape target = node.reshape_shape;
    std::size_t infer_axis = target.size();
    for (std::size_t axis = 0; axis < target.size(); ++axis) {
        Dim& dim = target[axis];
        if (dim.is_infer() || (dim.is_constant() && dim.value == -1)) {
            if (infer_axis != target.size()) {
                throw GraphError(node_label(node) +
                                 ": Reshape has multiple inferred dimensions");
            }
            infer_axis = axis;
            dim = Dim::infer();
        } else if (dim.is_constant() && dim.value == 0) {
            if (axis >= input.shape.size()) {
                throw GraphError(node_label(node) +
                                 ": Reshape copy dimension is out of range");
            }
            dim = input.shape[axis];
        } else if (dim.is_symbol()) {
            const auto found = symbol_values.find(dim.symbol);
            if (found == symbol_values.end()) {
                throw GraphError(node_label(node) +
                                 ": Reshape target symbol '" + dim.symbol +
                                 "' has no runtime binding");
            }
            dim = Dim::constant(found->second);
        } else if (dim.is_constant() && dim.value < 0) {
            throw GraphError(node_label(node) +
                             ": Reshape target has a negative dimension");
        }
    }

    const std::size_t input_numel = input.data.size();
    std::size_t known_product = 1;
    for (std::size_t axis = 0; axis < target.size(); ++axis) {
        if (axis == infer_axis) {
            continue;
        }
        const std::size_t extent =
            static_cast<std::size_t>(target[axis].value);
        if (extent != 0 &&
            known_product > std::numeric_limits<std::size_t>::max() / extent) {
            throw GraphError(node_label(node) +
                             ": Reshape target element count overflows size_t");
        }
        known_product *= extent;
    }
    if (infer_axis != target.size()) {
        if (known_product == 0 || input_numel % known_product != 0) {
            throw GraphError(node_label(node) +
                             ": cannot infer Reshape -1 dimension");
        }
        target[infer_axis] =
            Dim::constant(static_cast<std::int64_t>(input_numel / known_product));
    } else if (known_product != input_numel) {
        throw GraphError(node_label(node) +
                         ": Reshape target element count mismatch");
    }

    Tensor output;
    output.dtype = input.dtype;
    output.shape = std::move(target);
    output.data = input.data;
    if (checked_numel(output.shape, node_label(node)) != output.data.size()) {
        throw GraphError(node_label(node) +
                         ": Reshape output element count mismatch");
    }
    return output;
}

Tensor eval_transpose(const Node& node, const Tensor& input) {
    validate_tensor(input, node_label(node) + " input");
    const Shape output_shape =
        ShapeInference::transpose_shape(input.shape, node.perm);
    Tensor output;
    output.dtype = input.dtype;
    output.shape = output_shape;
    output.data.resize(checked_numel(output_shape, node_label(node)));

    const std::vector<std::size_t> input_strides =
        row_major_strides(input.shape);
    for (std::size_t linear = 0; linear < output.data.size(); ++linear) {
        const std::vector<std::size_t> output_coordinates(
            coordinates(linear, output_shape));
        std::vector<std::size_t> input_coordinates(input.shape.size(), 0);
        for (std::size_t axis = 0; axis < output_shape.size(); ++axis) {
            const std::size_t input_axis =
                static_cast<std::size_t>(node.perm[axis]);
            input_coordinates[input_axis] = output_coordinates[axis];
        }
        std::size_t input_offset = 0;
        for (std::size_t axis = 0; axis < input.shape.size(); ++axis) {
            input_offset += input_coordinates[axis] * input_strides[axis];
        }
        output.data[linear] = input.data[input_offset];
    }
    return output;
}

Tensor eval_concat(const Node& node, const std::vector<Tensor>& inputs) {
    if (inputs.empty()) {
        throw GraphError(node_label(node) + ": Concat needs at least one input");
    }
    for (const Tensor& input : inputs) {
        validate_tensor(input, node_label(node) + " input");
        if (input.dtype != inputs.front().dtype) {
            throw GraphError(node_label(node) + ": Concat dtype mismatch");
        }
        if (input.shape.size() != inputs.front().shape.size()) {
            throw GraphError(node_label(node) + ": Concat rank mismatch");
        }
    }
    const Shape& first_shape = inputs.front().shape;
    if (node.concat_axis < 0 ||
        static_cast<std::size_t>(node.concat_axis) >= first_shape.size()) {
        throw GraphError(node_label(node) + ": Concat axis is out of range");
    }
    const std::size_t axis = static_cast<std::size_t>(node.concat_axis);

    Shape output_shape = first_shape;
    std::size_t axis_total = 0;
    for (const Tensor& input : inputs) {
        for (std::size_t dim = 0; dim < first_shape.size(); ++dim) {
            if (dim == axis) {
                continue;
            }
            if (input.shape[dim] != first_shape[dim]) {
                throw GraphError(node_label(node) +
                                 ": Concat non-axis dimension mismatch");
            }
        }
        axis_total += static_cast<std::size_t>(input.shape[axis].value);
    }
    output_shape[axis] =
        Dim::constant(static_cast<std::int64_t>(axis_total));

    Tensor output;
    output.dtype = inputs.front().dtype;
    output.shape = output_shape;
    output.data.resize(checked_numel(output_shape, node_label(node)));

    const std::vector<std::size_t> output_strides =
        row_major_strides(output_shape);
    std::size_t axis_offset = 0;
    for (const Tensor& input : inputs) {
        const std::vector<std::size_t> input_strides =
            row_major_strides(input.shape);
        for (std::size_t linear = 0; linear < input.data.size(); ++linear) {
            const std::vector<std::size_t> input_coordinates =
                coordinates(linear, input.shape);
            std::size_t output_offset = 0;
            for (std::size_t dim = 0; dim < input.shape.size(); ++dim) {
                const std::size_t coordinate =
                    dim == axis ? input_coordinates[dim] + axis_offset
                                : input_coordinates[dim];
                output_offset += coordinate * output_strides[dim];
            }
            output.data[output_offset] = input.data[linear];
        }
        axis_offset += static_cast<std::size_t>(input.shape[axis].value);
    }
    return output;
}

Tensor eval_unary_activation(const Node& node, const Tensor& input,
                             Activation activation) {
    validate_tensor(input, node_label(node) + " input");
    Tensor output = input;
    apply_activation_tensor(output, activation);
    return output;
}

void validate_binding(const Node& input_node_spec, const Tensor& binding) {
    if (binding.dtype != input_node_spec.dtype) {
        throw GraphError("input '" + input_node_spec.name + "' dtype mismatch");
    }
    if (binding.shape.size() != input_node_spec.shape.size()) {
        throw GraphError("input '" + input_node_spec.name + "' rank mismatch");
    }
    validate_tensor(binding, "input '" + input_node_spec.name + "'");
    for (std::size_t axis = 0; axis < binding.shape.size(); ++axis) {
        const Dim& expected = input_node_spec.shape[axis];
        const Dim& actual = binding.shape[axis];
        if (expected.is_constant() && expected.value != actual.value) {
            throw GraphError("input '" + input_node_spec.name +
                             "' dimension mismatch at axis " +
                             std::to_string(axis));
        }
    }
}

}  // namespace

Tensor Evaluator::evaluate_node(const Graph& graph, NodeId node_id,
                                const std::map<NodeId, Tensor>& input_values) {
    const Node& node = graph.node(node_id);
    if (node.op == OpType::Constant) {
        return make_constant_node_tensor(node);
    }
    if (node.op == OpType::Input) {
        const auto found = input_values.find(node_id);
        if (found == input_values.end()) {
            throw GraphError("no binding supplied for input '" + node.name + "'");
        }
        validate_binding(node, found->second);
        return found->second;
    }

    std::vector<Tensor> arguments;
    arguments.reserve(node.inputs.size());
    for (NodeId input_id : node.inputs) {
        const auto found = input_values.find(input_id);
        if (found == input_values.end()) {
            throw GraphError(node_label(node) + ": input value " +
                             std::to_string(input_id) + " is unavailable");
        }
        arguments.push_back(found->second);
    }

    switch (node.op) {
        case OpType::Add:
        case OpType::Mul:
            if (arguments.size() != 2U) {
                throw GraphError(node_label(node) + ": expected 2 inputs");
            }
            return eval_binary(node, arguments[0], arguments[1],
                               node.op == OpType::Mul);
        case OpType::Conv2D: {
            if (arguments.size() != 2U && arguments.size() != 3U) {
                throw GraphError(node_label(node) +
                                 ": expected 2 or 3 inputs");
            }
            return eval_conv2d(node, arguments[0], arguments[1],
                               arguments.size() == 3U ? &arguments[2] : nullptr);
        }
        case OpType::BatchNorm:
            if (arguments.size() != 5U) {
                throw GraphError(node_label(node) + ": expected 5 inputs");
            }
            return eval_batch_norm(node, arguments[0], arguments[1],
                                   arguments[2], arguments[3], arguments[4]);
        case OpType::MatMul:
            if (arguments.size() != 2U) {
                throw GraphError(node_label(node) + ": expected 2 inputs");
            }
            return eval_matmul(node, arguments[0], arguments[1]);
        case OpType::Gemm:
        case OpType::FusedGemm:
            if (arguments.size() != 3U) {
                throw GraphError(node_label(node) + ": expected 3 inputs");
            }
            return eval_gemm(node, arguments[0], arguments[1], arguments[2]);
        case OpType::Reshape:
            if (arguments.size() != 1U) {
                throw GraphError(node_label(node) + ": expected 1 input");
            }
            return eval_reshape(node, arguments[0],
                                graph.node(node.inputs[0]).shape);
        case OpType::Transpose:
            if (arguments.size() != 1U) {
                throw GraphError(node_label(node) + ": expected 1 input");
            }
            return eval_transpose(node, arguments[0]);
        case OpType::Concat:
            return eval_concat(node, arguments);
        case OpType::Relu:
            if (arguments.size() != 1U) {
                throw GraphError(node_label(node) + ": expected 1 input");
            }
            return eval_unary_activation(node, arguments[0], Activation::Relu);
        case OpType::Sigmoid:
            if (arguments.size() != 1U) {
                throw GraphError(node_label(node) + ": expected 1 input");
            }
            return eval_unary_activation(node, arguments[0], Activation::Sigmoid);
        case OpType::Tanh:
            if (arguments.size() != 1U) {
                throw GraphError(node_label(node) + ": expected 1 input");
            }
            return eval_unary_activation(node, arguments[0], Activation::Tanh);
        case OpType::Identity:
            if (arguments.size() != 1U) {
                throw GraphError(node_label(node) + ": expected 1 input");
            }
            validate_tensor(arguments[0], node_label(node) + " input");
            return arguments[0];
        case OpType::Input:
        case OpType::Constant:
            break;
    }
    throw GraphError(node_label(node) + ": unsupported operator");
}

OutputBindings Evaluator::run(const Graph& graph, const InputBindings& inputs) {
    const std::vector<NodeId> order = graph.topological_order();
    std::map<NodeId, Tensor> values;

    for (NodeId node_id : order) {
        const Node& node = graph.node(node_id);
        if (node.op == OpType::Input) {
            const auto found = inputs.find(node_id);
            if (found == inputs.end()) {
                throw GraphError("no binding supplied for input '" + node.name +
                                 "'");
            }
            validate_binding(node, found->second);
            values.emplace(node_id, found->second);
        } else {
            values.emplace(node_id, evaluate_node(graph, node_id, values));
        }
    }

    OutputBindings outputs;
    for (const GraphOutput& output : graph.outputs()) {
        const auto found = values.find(output.source);
        if (found == values.end()) {
            throw GraphError("graph output '" + output.name +
                             "' source has no evaluated value");
        }
        outputs.emplace(output.name, found->second);
    }
    return outputs;
}

double max_abs_error(const Tensor& lhs, const Tensor& rhs) {
    validate_tensor(lhs, "max_abs_error lhs");
    validate_tensor(rhs, "max_abs_error rhs");
    if (lhs.dtype != rhs.dtype) {
        throw GraphError("max_abs_error dtype mismatch");
    }
    if (!shape_equal(lhs.shape, rhs.shape)) {
        throw GraphError("max_abs_error shape mismatch");
    }
    double maximum = 0.0;
    for (std::size_t index = 0; index < lhs.data.size(); ++index) {
        const double difference = std::abs(lhs.data[index] - rhs.data[index]);
        if (difference > maximum) {
            maximum = difference;
        }
    }
    return maximum;
}

bool allclose(const Tensor& lhs, const Tensor& rhs, double tolerance) {
    return max_abs_error(lhs, rhs) < tolerance;
}

}  // namespace graphopt
