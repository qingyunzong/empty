#include "graphopt/graph.hpp"

#include <algorithm>
#include <functional>
#include <queue>
#include <sstream>
#include <utility>

namespace graphopt {

const char* dtype_name(DType dtype) {
    switch (dtype) {
        case DType::Float32:
            return "float32";
        case DType::Float64:
            return "float64";
    }
    return "unknown";
}

Dim Dim::constant(std::int64_t value) {
    Dim dim;
    dim.kind = DimKind::Constant;
    dim.value = value;
    return dim;
}

Dim Dim::symbolic(std::string name) {
    if (name.empty()) {
        throw GraphError("symbolic dimension name must not be empty");
    }
    Dim dim;
    dim.kind = DimKind::Symbol;
    dim.value = 0;
    dim.symbol = std::move(name);
    return dim;
}

Dim Dim::infer() {
    Dim dim;
    dim.kind = DimKind::Infer;
    dim.value = -1;
    return dim;
}

bool Dim::is_constant() const noexcept {
    return kind == DimKind::Constant;
}

bool Dim::is_symbol() const noexcept {
    return kind == DimKind::Symbol;
}

bool Dim::is_infer() const noexcept {
    return kind == DimKind::Infer;
}

std::string Dim::to_string() const {
    switch (kind) {
        case DimKind::Constant:
            return std::to_string(value);
        case DimKind::Symbol:
            return symbol;
        case DimKind::Infer:
            return "?";
    }
    return "?";
}

bool operator==(const Dim& lhs, const Dim& rhs) noexcept {
    if (lhs.kind != rhs.kind) {
        return false;
    }
    switch (lhs.kind) {
        case DimKind::Constant:
            return lhs.value == rhs.value;
        case DimKind::Symbol:
            return lhs.symbol == rhs.symbol;
        case DimKind::Infer:
            return true;
    }
    return false;
}

bool operator!=(const Dim& lhs, const Dim& rhs) noexcept {
    return !(lhs == rhs);
}

std::string shape_to_string(const Shape& shape) {
    std::ostringstream out;
    out << '[';
    for (std::size_t index = 0; index < shape.size(); ++index) {
        if (index != 0) {
            out << ", ";
        }
        out << shape[index].to_string();
    }
    out << ']';
    return out.str();
}

bool shape_equal(const Shape& lhs, const Shape& rhs) noexcept {
    return lhs == rhs;
}

const char* op_name(OpType op) {
    switch (op) {
        case OpType::Input:
            return "Input";
        case OpType::Constant:
            return "Constant";
        case OpType::Add:
            return "Add";
        case OpType::Mul:
            return "Mul";
        case OpType::Conv2D:
            return "Conv2D";
        case OpType::BatchNorm:
            return "BatchNorm";
        case OpType::MatMul:
            return "MatMul";
        case OpType::Gemm:
            return "Gemm";
        case OpType::FusedGemm:
            return "FusedGemm";
        case OpType::Reshape:
            return "Reshape";
        case OpType::Transpose:
            return "Transpose";
        case OpType::Concat:
            return "Concat";
        case OpType::Relu:
            return "Relu";
        case OpType::Sigmoid:
            return "Sigmoid";
        case OpType::Tanh:
            return "Tanh";
        case OpType::Identity:
            return "Identity";
    }
    return "Unknown";
}

const char* activation_name(Activation activation) {
    switch (activation) {
        case Activation::None:
            return "None";
        case Activation::Relu:
            return "Relu";
        case Activation::Sigmoid:
            return "Sigmoid";
        case Activation::Tanh:
            return "Tanh";
    }
    return "Unknown";
}

GraphError::GraphError(const std::string& message) : std::runtime_error(message) {}

bool Tensor::has_concrete_shape() const noexcept {
    return std::all_of(shape.begin(), shape.end(), [](const Dim& dim) {
        return dim.is_constant();
    });
}

std::size_t Tensor::numel() const {
    if (!has_concrete_shape()) {
        throw GraphError("cannot compute element count for symbolic tensor shape " +
                         shape_to_string(shape));
    }
    std::size_t result = 1;
    for (const Dim& dim : shape) {
        if (dim.value < 0) {
            throw GraphError("negative tensor dimension in shape " +
                             shape_to_string(shape));
        }
        const std::size_t extent = static_cast<std::size_t>(dim.value);
        if (extent != 0 &&
            result > std::numeric_limits<std::size_t>::max() / extent) {
            throw GraphError("tensor element count overflows size_t for shape " +
                             shape_to_string(shape));
        }
        result *= extent;
    }
    return result;
}

Conv2DAttrs::Conv2DAttrs()
    : kernel(),
      stride{1, 1},
      padding{0, 0},
      dilation{1, 1} {}

NodeId Graph::add_input(std::string name, DType dtype, Shape shape) {
    for (const Dim& dim : shape) {
        if (dim.is_infer()) {
            throw GraphError("Input shape cannot contain an inferred dimension");
        }
        if (dim.is_constant() && dim.value < 0) {
            throw GraphError("Input shape contains a negative dimension");
        }
    }

    Node input;
    input.id = next_id_;
    input.name = make_unique_name(name, input.id);
    input.op = OpType::Input;
    input.dtype = dtype;
    input.shape = std::move(shape);

    nodes_.emplace(input.id, std::move(input));
    ++next_id_;
    return next_id_ - 1;
}

NodeId Graph::add_constant(std::string name, Tensor tensor) {
    if (!tensor.has_concrete_shape()) {
        throw GraphError("Constant tensor must have a concrete shape");
    }
    const std::size_t expected = tensor.numel();
    if (tensor.data.size() != expected) {
        throw GraphError("Constant tensor data length does not match shape " +
                         shape_to_string(tensor.shape));
    }

    Node constant;
    constant.id = next_id_;
    constant.name = make_unique_name(name, constant.id);
    constant.op = OpType::Constant;
    constant.dtype = tensor.dtype;
    constant.shape = std::move(tensor.shape);
    constant.values = std::move(tensor.data);

    nodes_.emplace(constant.id, std::move(constant));
    ++next_id_;
    return next_id_ - 1;
}

NodeId Graph::add_node(OpType op, std::string name, std::vector<NodeId> inputs) {
    if (op == OpType::Input || op == OpType::Constant) {
        throw GraphError("use add_input/add_constant to create source nodes");
    }

    Node node;
    node.id = next_id_;
    node.name = make_unique_name(name, node.id);
    node.op = op;
    node.inputs = std::move(inputs);

    nodes_.emplace(node.id, std::move(node));
    ++next_id_;
    return next_id_ - 1;
}

NodeId Graph::find_node(const std::string& name) const noexcept {
    for (const auto& entry : nodes_) {
        if (entry.second.name == name) {
            return entry.first;
        }
    }
    return kInvalidNode;
}

bool Graph::has_node(NodeId id) const noexcept {
    return nodes_.find(id) != nodes_.end();
}

Node& Graph::node(NodeId id) {
    const auto found = nodes_.find(id);
    if (found == nodes_.end()) {
        throw GraphError("unknown node id " + std::to_string(id));
    }
    return found->second;
}

const Node& Graph::node(NodeId id) const {
    const auto found = nodes_.find(id);
    if (found == nodes_.end()) {
        throw GraphError("unknown node id " + std::to_string(id));
    }
    return found->second;
}

const std::map<NodeId, Node>& Graph::nodes() const noexcept {
    return nodes_;
}

const std::vector<GraphOutput>& Graph::outputs() const noexcept {
    return outputs_;
}

std::vector<GraphOutput>& Graph::outputs() noexcept {
    return outputs_;
}

NodeId Graph::add_output(std::string name, NodeId source) {
    if (name.empty()) {
        throw GraphError("graph output name must not be empty");
    }
    if (!has_node(source)) {
        throw GraphError("graph output '" + name + "' references unknown node " +
                         std::to_string(source));
    }
    for (const GraphOutput& output : outputs_) {
        if (output.name == name) {
            throw GraphError("duplicate graph output name '" + name + "'");
        }
    }
    outputs_.push_back(GraphOutput{std::move(name), source});
    return source;
}

void Graph::erase_node(NodeId id) {
    if (!has_node(id)) {
        throw GraphError("cannot erase unknown node id " + std::to_string(id));
    }
    for (const auto& entry : nodes_) {
        if (entry.first == id) {
            continue;
        }
        for (NodeId input : entry.second.inputs) {
            if (input == id) {
                throw GraphError("cannot erase node '" + nodes_.at(id).name +
                                 "' while it is still referenced by '" +
                                 entry.second.name + "'");
            }
        }
    }
    for (const GraphOutput& output : outputs_) {
        if (output.source == id) {
            throw GraphError("cannot erase node '" + nodes_.at(id).name +
                             "' while it is a graph output source");
        }
    }
    nodes_.erase(id);
}

void Graph::redirect_inputs(NodeId from, NodeId to) {
    if (from == to) {
        return;
    }
    for (auto& entry : nodes_) {
        for (NodeId& input : entry.second.inputs) {
            if (input == from) {
                input = to;
            }
        }
    }
}

void Graph::redirect_outputs(NodeId from, NodeId to) {
    if (from == to) {
        return;
    }
    for (GraphOutput& output : outputs_) {
        if (output.source == from) {
            output.source = to;
        }
    }
}

std::vector<NodeId> Graph::topological_order() const {
    std::map<NodeId, std::size_t> indegree;
    std::map<NodeId, std::vector<NodeId>> consumers;

    for (const auto& entry : nodes_) {
        const NodeId id = entry.first;
        const Node& current = entry.second;
        if (current.id != id) {
            throw GraphError("node id/index mismatch for '" + current.name + "'");
        }
        indegree.emplace(id, 0);
    }

    for (const auto& entry : nodes_) {
        const Node& current = entry.second;
        if ((current.op == OpType::Input || current.op == OpType::Constant) &&
            !current.inputs.empty()) {
            throw GraphError("source node '" + current.name +
                             "' must not have inputs");
        }
        for (NodeId input : current.inputs) {
            if (!has_node(input)) {
                throw GraphError("node '" + current.name +
                                 "' references unknown input node " +
                                 std::to_string(input));
            }
            ++indegree[current.id];
            consumers[input].push_back(current.id);
        }
    }

    for (const GraphOutput& output : outputs_) {
        if (!has_node(output.source)) {
            throw GraphError("graph output '" + output.name +
                             "' references unknown node " +
                             std::to_string(output.source));
        }
    }

    std::priority_queue<NodeId, std::vector<NodeId>, std::greater<NodeId>> ready;
    for (const auto& entry : indegree) {
        if (entry.second == 0) {
            ready.push(entry.first);
        }
    }

    std::vector<NodeId> order;
    order.reserve(nodes_.size());
    while (!ready.empty()) {
        const NodeId current = ready.top();
        ready.pop();
        order.push_back(current);

        const auto consumer_found = consumers.find(current);
        if (consumer_found == consumers.end()) {
            continue;
        }
        for (NodeId consumer : consumer_found->second) {
            auto degree_found = indegree.find(consumer);
            if (degree_found == indegree.end()) {
                throw GraphError("internal indegree bookkeeping error");
            }
            if (degree_found->second == 0) {
                throw GraphError("internal topological-order underflow");
            }
            --degree_found->second;
            if (degree_found->second == 0) {
                ready.push(consumer);
            }
        }
    }

    if (order.size() != nodes_.size()) {
        std::ostringstream cycle_nodes;
        bool first = true;
        for (const auto& entry : indegree) {
            if (entry.second != 0) {
                if (!first) {
                    cycle_nodes << ", ";
                }
                first = false;
                cycle_nodes << nodes_.at(entry.first).name;
            }
        }
        throw GraphError("graph contains a directed cycle involving: " +
                         cycle_nodes.str());
    }

    std::map<std::string, NodeId> output_names;
    for (const GraphOutput& output : outputs_) {
        const auto inserted = output_names.emplace(output.name, output.source);
        if (!inserted.second) {
            throw GraphError("duplicate graph output name '" + output.name + "'");
        }
    }

    return order;
}

void Graph::validate_dag() const {
    static_cast<void>(topological_order());
}

std::string Graph::make_unique_name(const std::string& requested,
                                    NodeId id) const {
    std::string result = requested;
    if (result.empty()) {
        result = "__node_" + std::to_string(id);
    }
    if (find_node(result) != kInvalidNode) {
        throw GraphError("duplicate node name '" + result + "'");
    }
    return result;
}

}  // namespace graphopt
