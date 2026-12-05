#pragma once

#include <cstddef>
#include <stdexcept>
#include <vector>

#include "lora_sgmv/adapter_pool.hpp"
#include "lora_sgmv/types.hpp"

namespace lora_sgmv {

// Per-row LoRA binding for a mixed batch.
struct LoRASample {
    AdapterId adapter = kNoAdapter;  // kNoAdapter => passthrough row
    int rank = 0;
    float scale = 1.0f;  // alpha / r
};

namespace detail {

// Single-row LoRA GEMV, shared by the segmented kernel and the independent
// per-sample reference. Because both call sites execute this exact sequence
// of float operations, their outputs are bit-identical.
inline void computeLoraRow(const float* x, const AdapterWeights& w,
                           float scale, float* y, int in_features,
                           int out_features, int rank,
                           std::vector<float>& hidden) {
    if (static_cast<int>(hidden.size()) < rank) {
        hidden.resize(static_cast<std::size_t>(rank));
    }

    // hidden[j] = sum_k x[k] * A[k, j]
    for (int j = 0; j < rank; ++j) {
        float acc = 0.0f;
        for (int k = 0; k < in_features; ++k) {
            acc += x[k] * w.A[static_cast<std::size_t>(k) *
                                   static_cast<std::size_t>(rank) +
                               static_cast<std::size_t>(j)];
        }
        hidden[static_cast<std::size_t>(j)] = acc;
    }

    // y[t] += scale * sum_j hidden[j] * B[j, t]
    for (int t = 0; t < out_features; ++t) {
        float delta = 0.0f;
        for (int j = 0; j < rank; ++j) {
            delta += hidden[static_cast<std::size_t>(j)] *
                     w.B[static_cast<std::size_t>(j) *
                             static_cast<std::size_t>(out_features) +
                         static_cast<std::size_t>(t)];
        }
        y[t] += scale * delta;
    }
}

inline void validateInputs(const AdapterPool& pool,
                           const std::vector<LoRASample>& samples,
                           const float* x, const float* y_base, float* y,
                           int in_features, int out_features) {
    if (in_features <= 0 || out_features <= 0) {
        throw std::invalid_argument("sgmv: feature dimensions must be positive");
    }
    const int batch = static_cast<int>(samples.size());
    if (batch == 0) {
        return;
    }
    if (x == nullptr || y_base == nullptr || y == nullptr) {
        throw std::invalid_argument("sgmv: null tensor pointer");
    }
    for (const LoRASample& sample : samples) {
        if (sample.adapter == kNoAdapter) {
            continue;
        }
        const AdapterWeights* w = pool.weights(sample.adapter);
        if (w == nullptr) {
            throw std::invalid_argument(
                "sgmv: adapter not pinned on device (call AdapterPool::acquire)");
        }
        const AdapterSpec& spec = w->spec;
        if (spec.in_features != in_features ||
            spec.out_features != out_features || spec.rank != sample.rank) {
            throw std::invalid_argument(
                "sgmv: sample metadata does not match adapter spec");
        }
        if (sample.scale != spec.alpha / static_cast<float>(spec.rank)) {
            throw std::invalid_argument(
                "sgmv: scale must equal alpha / rank");
        }
    }
}

}  // namespace detail

// Segmented Gather Matrix-Vector kernel. Rows are walked in order and split
// into maximal segments sharing one adapter; each segment is dispatched as a
// grouped LoRA computation. LoRA-disabled rows pass Y_base through unchanged.
inline void sgmvSegmented(const AdapterPool& pool,
                          const std::vector<LoRASample>& samples,
                          const float* x, const float* y_base, float* y,
                          int in_features, int out_features) {
    detail::validateInputs(pool, samples, x, y_base, y, in_features,
                           out_features);
    const int batch = static_cast<int>(samples.size());
    std::vector<float> hidden;

    int row = 0;
    while (row < batch) {
        const std::size_t out_offset =
            static_cast<std::size_t>(row) *
            static_cast<std::size_t>(out_features);
        const LoRASample& sample = samples[static_cast<std::size_t>(row)];

        if (sample.adapter == kNoAdapter) {
            for (int t = 0; t < out_features; ++t) {
                y[out_offset + static_cast<std::size_t>(t)] =
                    y_base[out_offset + static_cast<std::size_t>(t)];
            }
            ++row;
            continue;
        }

        // Gather the maximal run of rows bound to the same adapter.
        int end = row + 1;
        while (end < batch &&
               samples[static_cast<std::size_t>(end)].adapter ==
                   sample.adapter) {
            ++end;
        }

        const AdapterWeights* w = pool.weights(sample.adapter);
        for (int seg_row = row; seg_row < end; ++seg_row) {
            const std::size_t in_off =
                static_cast<std::size_t>(seg_row) *
                static_cast<std::size_t>(in_features);
            const std::size_t out_off =
                static_cast<std::size_t>(seg_row) *
                static_cast<std::size_t>(out_features);
            for (int t = 0; t < out_features; ++t) {
                y[out_off + static_cast<std::size_t>(t)] =
                    y_base[out_off + static_cast<std::size_t>(t)];
            }
            detail::computeLoraRow(
                x + in_off, *w, samples[static_cast<std::size_t>(seg_row)].scale,
                y + out_off, in_features, out_features, sample.rank, hidden);
        }
        row = end;
    }
}

// Independent reference: each row is processed in isolation with its own
// scratch buffer, mimicking per-request eager execution. Deliberately shares
// the row kernel with sgmvSegmented so the two paths agree bit-for-bit.
inline void sgmvPerSampleReference(
    const AdapterPool& pool, const std::vector<LoRASample>& samples,
    const float* x, const float* y_base, float* y, int in_features,
    int out_features) {
    detail::validateInputs(pool, samples, x, y_base, y, in_features,
                           out_features);
    const int batch = static_cast<int>(samples.size());

    for (int row = 0; row < batch; ++row) {
        const std::size_t in_off =
            static_cast<std::size_t>(row) * static_cast<std::size_t>(in_features);
        const std::size_t out_off =
            static_cast<std::size_t>(row) *
            static_cast<std::size_t>(out_features);
        for (int t = 0; t < out_features; ++t) {
            y[out_off + static_cast<std::size_t>(t)] =
                y_base[out_off + static_cast<std::size_t>(t)];
        }

        const LoRASample& sample = samples[static_cast<std::size_t>(row)];
        if (sample.adapter == kNoAdapter) {
            continue;
        }
        const AdapterWeights* w = pool.weights(sample.adapter);
        std::vector<float> hidden;
        detail::computeLoraRow(x + in_off, *w, sample.scale, y + out_off,
                               in_features, out_features, sample.rank,
                               hidden);
    }
}

}  // namespace lora_sgmv
