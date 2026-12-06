#pragma once

#include <map>
#include <string>

#include "graphopt/graph.hpp"

namespace graphopt {

using InputBindings = std::map<NodeId, Tensor>;
using OutputBindings = std::map<std::string, Tensor>;

class Evaluator {
public:
    // Evaluates the graph with concrete bindings for every non-constant Input
    // node that contributes to an output. Results are keyed by GraphOutput.name.
    static OutputBindings run(const Graph& graph, const InputBindings& inputs);

    // Evaluates one non-Input/node using already evaluated input tensors.
    static Tensor evaluate_node(const Graph& graph,
                                NodeId node_id,
                                const std::map<NodeId, Tensor>& input_values);
};

double max_abs_error(const Tensor& lhs, const Tensor& rhs);
bool allclose(const Tensor& lhs, const Tensor& rhs, double tolerance = 1e-5);

}  // namespace graphopt
