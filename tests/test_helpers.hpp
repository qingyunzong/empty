#pragma once

#include <cstdint>
#include <memory>
#include <vector>

#include "lora_sgmv/types.hpp"

namespace lora_sgmv_test {

// Deterministic pseudo-random float in [-1, 1], reproducible across runs.
inline float deterministicFloat(std::uint64_t seed) {
    std::uint64_t x = seed;
    x ^= x << 13;
    x ^= x >> 7;
    x ^= x << 17;
    const auto bits = static_cast<std::uint32_t>(x & 0xFFFFu);
    return static_cast<float>(static_cast<int>(bits) - 32768) / 32768.0f;
}

inline std::shared_ptr<lora_sgmv::AdapterWeights> makeAdapter(
    lora_sgmv::AdapterId id, int in_features, int out_features, int rank,
    float alpha) {
    auto weights = std::make_shared<lora_sgmv::AdapterWeights>();
    weights->spec = lora_sgmv::AdapterSpec{id, in_features, out_features,
                                           rank, alpha};
    const std::size_t a_count =
        static_cast<std::size_t>(in_features) * static_cast<std::size_t>(rank);
    const std::size_t b_count =
        static_cast<std::size_t>(rank) * static_cast<std::size_t>(out_features);
    weights->A.resize(a_count);
    weights->B.resize(b_count);
    std::uint64_t seed = static_cast<std::uint64_t>(id) * 1000003ULL + 17ULL;
    for (float& v : weights->A) {
        v = deterministicFloat(seed++);
    }
    for (float& v : weights->B) {
        v = deterministicFloat(seed++);
    }
    return weights;
}

inline std::vector<float> makeMatrix(std::size_t count, std::uint64_t seed) {
    std::vector<float> out(count);
    for (std::size_t i = 0; i < count; ++i) {
        out[i] = deterministicFloat(seed + i);
    }
    return out;
}

// Direct, obviously-correct LoRA row evaluation used to validate the kernel
// against an independently written formula (not the production row kernel).
inline void referenceLoraRow(
    const float* x, const lora_sgmv::AdapterWeights& w, float scale,
    const float* y_base, float* y, int in_features, int out_features,
    int rank) {
    std::vector<float> hidden(static_cast<std::size_t>(rank), 0.0f);
    for (int k = 0; k < in_features; ++k) {
        for (int j = 0; j < rank; ++j) {
            hidden[static_cast<std::size_t>(j)] +=
                x[k] * w.A[static_cast<std::size_t>(k) *
                               static_cast<std::size_t>(rank) +
                           static_cast<std::size_t>(j)];
        }
    }
    for (int t = 0; t < out_features; ++t) {
        float delta = 0.0f;
        for (int j = 0; j < rank; ++j) {
            delta += hidden[static_cast<std::size_t>(j)] *
                     w.B[static_cast<std::size_t>(j) *
                             static_cast<std::size_t>(out_features) +
                         static_cast<std::size_t>(t)];
        }
        y[t] = y_base[t] + scale * delta;
    }
}

}  // namespace lora_sgmv_test
