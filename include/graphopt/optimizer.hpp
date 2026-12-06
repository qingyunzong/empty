#pragma once

#include <cstddef>

#include "graphopt/graph.hpp"

namespace graphopt {

struct OptimizeOptions {
    bool constant_folding = true;
    bool dead_code_elimination = true;
    bool conv_batch_norm_fusion = true;
    bool matmul_add_fusion = true;
    bool gemm_activation_fusion = true;
    bool reshape_transpose_simplification = true;
};

struct OptimizeReport {
    std::size_t folded_constants = 0;
    std::size_t eliminated_dead_nodes = 0;
    std::size_t fused_conv_batch_norm = 0;
    std::size_t fused_matmul_add = 0;
    std::size_t fused_gemm_activation = 0;
    std::size_t collapsed_reshapes = 0;
    std::size_t cancelled_transposes = 0;
    std::size_t simplified_identities = 0;
};

class Optimizer {
public:
    static OptimizeReport optimize(Graph& graph,
                                   const OptimizeOptions& options = OptimizeOptions{});

    static std::size_t fold_constants(Graph& graph);
    static std::size_t eliminate_dead_nodes(Graph& graph);

    // Each pass returns the number of fused/collapsed groups. Passes are
    // idempotent and leave the graph topologically valid.
    static std::size_t fuse_conv_batch_norm(Graph& graph);
    static std::size_t fuse_matmul_add(Graph& graph);
    static std::size_t fuse_gemm_activation(Graph& graph);
    static std::size_t collapse_reshape_transpose(Graph& graph);
};

}  // namespace graphopt
