#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

namespace lora_sgmv {

using AdapterId = std::uint32_t;

// Sentinel marking a row that must pass through the base output untouched.
constexpr AdapterId kNoAdapter = AdapterId{0};

// LoRA adapter specification. A LoRA layer factorizes the weight delta as
// delta_W = (alpha / r) * B(r x out) * A(in x r), so A has shape
// [in_features, rank] and B has shape [rank, out_features], both row-major.
struct AdapterSpec {
    AdapterId id = kNoAdapter;
    int in_features = 0;
    int out_features = 0;
    int rank = 0;
    float alpha = 1.0f;

    std::size_t bytes() const {
        const std::size_t elems =
            static_cast<std::size_t>(in_features) * static_cast<std::size_t>(rank) +
            static_cast<std::size_t>(rank) * static_cast<std::size_t>(out_features);
        return elems * sizeof(float);
    }
};

// Adapter weight payload. A and B are stored row-major and flat:
//   A[k * rank + j]        in_features * rank elements
//   B[j * out_features + t] rank * out_features elements
struct AdapterWeights {
    AdapterSpec spec;
    std::vector<float> A;
    std::vector<float> B;

    std::size_t bytes() const {
        return A.size() * sizeof(float) + B.size() * sizeof(float);
    }
};

}  // namespace lora_sgmv
