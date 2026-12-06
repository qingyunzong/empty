#pragma once

#include <cstddef>
#include <cstdint>
#include <limits>
#include <map>
#include <stdexcept>
#include <string>
#include <vector>

namespace graphopt {

using NodeId = std::size_t;

inline constexpr NodeId kInvalidNode = std::numeric_limits<NodeId>::max();

enum class DType {
    Float32,
    Float64,
};

const char* dtype_name(DType dtype);

enum class DimKind {
    Constant,
    Symbol,
    Infer,
};

struct Dim {
    DimKind kind = DimKind::Constant;
    std::int64_t value = 0;
    std::string symbol;

    static Dim constant(std::int64_t value);
    static Dim symbolic(std::string name);
    static Dim infer();

    [[nodiscard]] bool is_constant() const noexcept;
    [[nodiscard]] bool is_symbol() const noexcept;
    [[nodiscard]] bool is_infer() const noexcept;
    [[nodiscard]] std::string to_string() const;
};

bool operator==(const Dim& lhs, const Dim& rhs) noexcept;
bool operator!=(const Dim& lhs, const Dim& rhs) noexcept;

using Shape = std::vector<Dim>;

std::string shape_to_string(const Shape& shape);
bool shape_equal(const Shape& lhs, const Shape& rhs) noexcept;

enum class OpType {
    Input,
    Constant,
    Add,
    Mul,
    Conv2D,
    BatchNorm,
    MatMul,
    Gemm,
    FusedGemm,
    Reshape,
    Transpose,
    Concat,
    Relu,
    Sigmoid,
    Tanh,
    Identity,
};

const char* op_name(OpType op);

enum class Activation {
    None,
    Relu,
    Sigmoid,
    Tanh,
};

const char* activation_name(Activation activation);

class GraphError : public std::runtime_error {
public:
    explicit GraphError(const std::string& message);
};

struct Tensor {
    DType dtype = DType::Float32;
    Shape shape;
    std::vector<double> data;

    [[nodiscard]] bool has_concrete_shape() const noexcept;
    [[nodiscard]] std::size_t numel() const;
};

struct Conv2DAttrs {
    std::vector<std::int64_t> kernel;
    std::vector<std::int64_t> stride;
    std::vector<std::int64_t> padding;
    std::vector<std::int64_t> dilation;

    Conv2DAttrs();
};

struct GemmAttrs {
    double alpha = 1.0;
    double beta = 1.0;
    bool trans_a = false;
    bool trans_b = false;
    Activation activation = Activation::None;
};

struct Node {
    NodeId id = kInvalidNode;
    std::string name;
    OpType op = OpType::Input;
    std::vector<NodeId> inputs;

    // Output specification for Input nodes and the cached static inferred
    // specification for every other node.
    DType dtype = DType::Float32;
    Shape shape;

    // Constant payload. Only used when op == Constant.
    std::vector<double> values;

    Conv2DAttrs conv;
    double epsilon = 1e-5;
    Shape reshape_shape;
    std::vector<std::int64_t> perm;
    std::int64_t concat_axis = 0;
    GemmAttrs gemm;
};

struct GraphOutput {
    std::string name;
    NodeId source = kInvalidNode;
};

class Graph {
public:
    NodeId add_input(std::string name, DType dtype, Shape shape);
    NodeId add_constant(std::string name, Tensor tensor);
    NodeId add_node(OpType op, std::string name, std::vector<NodeId> inputs);

    NodeId find_node(const std::string& name) const noexcept;
    bool has_node(NodeId id) const noexcept;

    Node& node(NodeId id);
    const Node& node(NodeId id) const;

    const std::map<NodeId, Node>& nodes() const noexcept;
    const std::vector<GraphOutput>& outputs() const noexcept;
    std::vector<GraphOutput>& outputs() noexcept;

    NodeId add_output(std::string name, NodeId source);

    void erase_node(NodeId id);
    void redirect_inputs(NodeId from, NodeId to);
    void redirect_outputs(NodeId from, NodeId to);

    // Throws GraphError on missing inputs, missing output sources, malformed
    // nodes, or cycles. Returns a deterministic topological order otherwise.
    std::vector<NodeId> topological_order() const;
    void validate_dag() const;

private:
    std::string make_unique_name(const std::string& requested, NodeId id) const;

    std::map<NodeId, Node> nodes_;
    std::vector<GraphOutput> outputs_;
    NodeId next_id_ = 0;
};

}  // namespace graphopt
