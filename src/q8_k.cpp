#include "kquant/kquant.hpp"

#include <algorithm>
#include <cmath>

namespace kquant {

void quantize_row_q8_K(const float* x, block_q8_K* y, int element_count) {
    const int block_count = element_count / QK_K;

    for (int b = 0; b < block_count; ++b) {
        const float* src = x + static_cast<ptrdiff_t>(b) * QK_K;
        block_q8_K& dst = y[b];

        float amax = 0.0f;
        for (int i = 0; i < QK_K; ++i) {
            amax = std::max(amax, std::fabs(src[i]));
        }
        if (!(amax > 0.0f)) {  // also catches NaN-defensive zero blocks
            dst.d = 0.0f;
            for (int i = 0; i < QK_K; ++i) {
                dst.qs[i] = 0;
            }
            for (int g = 0; g < QK_K / 16; ++g) {
                dst.bsums[g] = 0;
            }
            continue;
        }

        const float d = amax / 127.0f;
        const float inv_d = 1.0f / d;
        dst.d = d;

        for (int g = 0; g < QK_K / 16; ++g) {
            int32_t sum = 0;
            for (int j = 0; j < 16; ++j) {
                const int i = g * 16 + j;
                // Round half away from zero, matching the GGML reference kernel.
                const float q = src[i] * inv_d;
                int32_t qi = static_cast<int32_t>(std::lround(q));
                qi = std::max(-128, std::min(127, qi));
                dst.qs[i] = static_cast<int8_t>(qi);
                sum += qi;
            }
            dst.bsums[g] = static_cast<int16_t>(sum);
        }
    }
}

void dequantize_row_q8_K(const block_q8_K* x, float* y, int element_count) {
    const int block_count = element_count / QK_K;
    for (int b = 0; b < block_count; ++b) {
        const block_q8_K& src = x[b];
        float* dst = y + static_cast<ptrdiff_t>(b) * QK_K;
        for (int i = 0; i < QK_K; ++i) {
            dst[i] = src.d * static_cast<float>(src.qs[i]);
        }
    }
}

}  // namespace kquant
