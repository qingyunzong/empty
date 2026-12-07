#include "kquant/kquant.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace kquant {

namespace {

int clampi(int v, int lo, int hi) {
    return std::max(lo, std::min(hi, v));
}

// Recover the signed 6-bit weight (-32..31) at position i from the ql/qh
// bit planes of a Q6_K block.
int q6_weight(const block_q6_K& blk, int i) {
    const int lo4 = (i < 128) ? (blk.ql[i] & 0x0Fu)
                              : ((blk.ql[i - 128] >> 4) & 0x0Fu);
    const int hi2 = (blk.qh[i / 4] >> ((i % 4) * 2)) & 0x03u;
    const uint32_t raw = static_cast<uint32_t>(lo4) | (static_cast<uint32_t>(hi2) << 4);
    return static_cast<int>(raw) - 32;
}

}  // namespace

void quantize_row_q6_K(const float* x, block_q6_K* y, int element_count) {
    const int block_count = element_count / QK_K;

    for (int b = 0; b < block_count; ++b) {
        const float* src = x + static_cast<ptrdiff_t>(b) * QK_K;
        block_q6_K& dst = y[b];
        std::memset(&dst, 0, sizeof(dst));

        float sub_amax[16];
        float global_amax = 0.0f;
        for (int s = 0; s < 16; ++s) {
            float amax = 0.0f;
            for (int j = 0; j < 16; ++j) {
                amax = std::max(amax, std::fabs(src[16 * s + j]));
            }
            sub_amax[s] = amax;
            global_amax = std::max(global_amax, amax);
        }

        if (!(global_amax > 0.0f)) {
            dst.d = fp32_to_fp16(0.0f);
            for (int s = 0; s < 16; ++s) {
                dst.scales[s] = 0;
            }
            continue;
        }

        // Weights are signed 6-bit values in [-32, 31], so a sub-block step is
        // amax/31. The global d is the largest such step; the int8 per-block
        // scale expresses each sub-block step relative to d and stays <= 127.
        float d_max = 0.0f;
        for (int s = 0; s < 16; ++s) {
            d_max = std::max(d_max, sub_amax[s] / 31.0f);
        }
        uint16_t d_bits = fp32_to_fp16(d_max);
        if (d_bits == 0u) {
            d_bits = 0x0001u;
        }
        const float d = fp16_to_fp32(d_bits);
        dst.d = d_bits;
        const float inv_d = 1.0f / d;

        for (int s = 0; s < 16; ++s) {
            // scale = (amax/31) / d, keeping d * scale equal to the sub-block
            // quantization step amax/31.
            int scale = static_cast<int>(std::lround((sub_amax[s] / 31.0f) * inv_d));
            scale = clampi(scale, 0, 127);
            dst.scales[s] = static_cast<int8_t>(scale);

            // A zero scale means the sub-block is silent; every weight then
            // quantizes to q = 0 (raw field 32) below via the normal path.
            const float sub_d = d * static_cast<float>(scale);
            const float inv_sub_d = scale == 0 ? 0.0f : 1.0f / sub_d;
            for (int j = 0; j < 16; ++j) {
                const int i = 16 * s + j;
                int q = scale == 0 ? 0
                         : static_cast<int>(std::lround(src[i] * inv_sub_d));
                q = clampi(q, -32, 31);
                const uint32_t raw = static_cast<uint32_t>(q + 32);  // unsigned 6-bit field

                if (i < 128) {
                    dst.ql[i] = static_cast<uint8_t>((dst.ql[i] & 0xF0u) | (raw & 0x0Fu));
                } else {
                    const int k = i - 128;
                    dst.ql[k] = static_cast<uint8_t>((dst.ql[k] & 0x0Fu) | ((raw & 0x0Fu) << 4));
                }
                dst.qh[i / 4] = static_cast<uint8_t>(
                    dst.qh[i / 4] | (((raw & 0x30u) >> 4) << ((i % 4) * 2)));
            }
        }
    }
}

void dequantize_row_q6_K(const block_q6_K* x, float* y, int element_count) {
    const int block_count = element_count / QK_K;

    for (int b = 0; b < block_count; ++b) {
        const block_q6_K& src = x[b];
        float* dst = y + static_cast<ptrdiff_t>(b) * QK_K;
        const float d = fp16_to_fp32(src.d);

        for (int i = 0; i < QK_K; ++i) {
            const int q = q6_weight(src, i);
            const int scale = src.scales[i / 16];
            dst[i] = d * static_cast<float>(scale) * static_cast<float>(q);
        }
    }
}

float vec_dot_q6_K_q8_K(const block_q6_K* w, const block_q8_K* a) {
    const float d = fp16_to_fp32(w->d);
    int64_t isum = 0;

    for (int s = 0; s < 16; ++s) {
        const int scale = w->scales[s];
        int64_t sub_sum = 0;
        for (int j = 0; j < 16; ++j) {
            const int i = 16 * s + j;
            sub_sum += static_cast<int64_t>(q6_weight(*w, i)) *
                       static_cast<int64_t>(a->qs[i]);
        }
        isum += static_cast<int64_t>(scale) * sub_sum;
    }

    return d * static_cast<float>(isum) * a->d;
}

}  // namespace kquant
