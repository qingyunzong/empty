#include "kquant/kquant.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace kquant {

namespace {

// Sign-extend a raw 6-bit unsigned field into a signed int value.
int sign_extend_6(uint32_t raw) {
    const uint32_t v = raw & 0x3Fu;
    return (v & 0x20u) ? static_cast<int>(v) - 64 : static_cast<int>(v);
}

// The m field is an unsigned 6-bit offset even though it is carried in int8.
int unsigned_6(const int8_t v) {
    return static_cast<int>(static_cast<uint8_t>(v)) & 0x3F;
}

int clampi(int v, int lo, int hi) {
    return std::max(lo, std::min(hi, v));
}

}  // namespace

void unpack_q4_K_scales(const uint8_t scales[12], int8_t sc[8], int8_t m[8]) {
    // First four (sc, m) pairs: full low-6-bit fields in bytes 0..7.
    for (int j = 0; j < 4; ++j) {
        sc[j] = sign_extend_6(scales[j] & 0x3Fu);
        m[j]  = static_cast<int8_t>(scales[4 + j] & 0x3Fu);  // m is unsigned 0..63
    }
    // Last four pairs: low nibbles live in bytes 8..11, high 2 bits borrow the
    // top 2 bits of the corresponding first-half bytes.
    for (int j = 0; j < 4; ++j) {
        const uint32_t sc_raw = (scales[8 + j] & 0x0Fu) | ((scales[j]     & 0xC0u) >> 2);
        const uint32_t m_raw  = ((scales[8 + j] >> 4) & 0x0Fu) |
                                ((scales[4 + j] & 0xC0u) >> 2);
        sc[4 + j] = sign_extend_6(sc_raw);
        m[4 + j]  = static_cast<int8_t>(m_raw & 0x3Fu);       // m is unsigned 0..63
    }
}

void pack_q4_K_scales(const int8_t sc[8], const int8_t m[8], uint8_t scales[12]) {
    uint8_t lo[16];
    for (int j = 0; j < 8; ++j) {
        lo[2 * j]     = static_cast<uint8_t>(sc[j] & 0x3F);
        lo[2 * j + 1] = static_cast<uint8_t>(m[j]  & 0x3F);
    }

    std::memset(scales, 0, 12);
    // Low 6 bits of the first eight values (sc[0..3], m[0..3]) fill bytes 0..7.
    for (int j = 0; j < 4; ++j) {
        scales[j]     = lo[2 * j] & 0x3Fu;
        scales[4 + j] = lo[2 * j + 1] & 0x3Fu;
    }
    // Low 4 bits of the last eight values are paired into bytes 8..11.
    for (int j = 0; j < 4; ++j) {
        scales[8 + j] = static_cast<uint8_t>((lo[8 + 2 * j] & 0x0Fu) |
                                             ((lo[9 + 2 * j] & 0x0Fu) << 4));
    }
    // High 2 bits of the last eight values borrow the top 2 bits of bytes 0..7.
    for (int j = 0; j < 4; ++j) {
        scales[j]     = static_cast<uint8_t>(scales[j]     | ((lo[8 + 2 * j] & 0x30u) << 2));
        scales[4 + j] = static_cast<uint8_t>(scales[4 + j] | ((lo[9 + 2 * j] & 0x30u) << 2));
    }
}

void quantize_row_q4_K(const float* x, block_q4_K* y, int element_count) {
    const int block_count = element_count / QK_K;

    for (int b = 0; b < block_count; ++b) {
        const float* src = x + static_cast<ptrdiff_t>(b) * QK_K;
        block_q4_K& dst = y[b];
        std::memset(&dst, 0, sizeof(dst));

        float gmax = src[0];
        float gmin = src[0];
        for (int i = 1; i < QK_K; ++i) {
            gmax = std::max(gmax, src[i]);
            gmin = std::min(gmin, src[i]);
        }

        // Exact all-zero block: emit zero scales/weights.
        if (gmax == 0.0f && gmin == 0.0f) {
            dst.d = fp32_to_fp16(0.0f);
            dst.dmin = fp32_to_fp16(0.0f);
            int8_t sc[8], m[8];
            for (int s = 0; s < 8; ++s) {
                sc[s] = 1;
                m[s]  = 0;
            }
            pack_q4_K_scales(sc, m, dst.scales);
            continue;
        }

        // Reconstruction is x = d * (sc * q - m) with q in [0,15], sc a positive
        // 6-bit scale and m a non-negative 6-bit offset. Size d against the
        // largest block magnitude so the offset m = round(-min/d) stays <= 63.
        float d = std::max(std::fabs(gmax), std::fabs(gmin)) / 63.0f;
        uint16_t d_bits = fp32_to_fp16(d);
        if (d_bits == 0u) {
            d_bits = 0x0001u;  // smallest positive FP16 subnormal
        }
        d = fp16_to_fp32(d_bits);
        dst.d = d_bits;
        dst.dmin = d_bits;  // offset scale shares the global scale

        int8_t sc_out[8];
        int8_t m_out[8];

        for (int s = 0; s < 8; ++s) {
            const int base = s * 32;
            float smax = src[base];
            float smin = src[base];
            for (int j = 1; j < 32; ++j) {
                smax = std::max(smax, src[base + j]);
                smin = std::min(smin, src[base + j]);
            }

            // Non-negative offset seed (q=0 reproduces the sub-block minimum) and
            // positive scale seed spanning smin..smax over the 16 nibble levels.
            const int m_seed = clampi(static_cast<int>(std::lround(-smin / d)), 0, 63);
            const int sc_seed = clampi(
                static_cast<int>(std::lround((smax / d + m_seed) / 15.0f)), 1, 63);

            int best_sc = sc_seed;
            int best_m = m_seed;
            double best_err = 1e300;
            int best_q[32];

            // Small neighborhood search absorbs FP16 rounding and clamp effects.
            for (int sc = std::max(1, sc_seed - 2); sc <= std::min(63, sc_seed + 2); ++sc) {
                for (int mc = m_seed - 2; mc <= m_seed + 2; ++mc) {
                    const int m = clampi(mc, 0, 63);
                    const float step = d * static_cast<float>(sc);
                    const float offset = static_cast<float>(m) / static_cast<float>(sc);
                    double err = 0.0;
                    int qs[32];
                    for (int j = 0; j < 32; ++j) {
                        int q = static_cast<int>(
                            std::lround(src[base + j] / step + offset));
                        q = clampi(q, 0, 15);
                        qs[j] = q;
                        const float recon =
                            d * static_cast<float>(sc * q - m);
                        const float e = recon - src[base + j];
                        err += static_cast<double>(e) * e;
                    }
                    if (err < best_err) {
                        best_err = err;
                        best_sc = sc;
                        best_m = m;
                        std::memcpy(best_q, qs, sizeof(qs));
                    }
                }
            }

            sc_out[s] = static_cast<int8_t>(best_sc);
            m_out[s]  = static_cast<int8_t>(best_m);

            // Nibble planes: low nibbles hold elements [base, base+32),
            // high nibbles hold the following 32 elements of each 64-group.
            const int group = s / 2;             // 64-element group
            const int plane = s % 2;             // 0 = low nibble plane, 1 = high
            for (int j = 0; j < 32; ++j) {
                uint8_t& byte = dst.qs[group * 32 + j];
                if (plane == 0) {
                    byte = static_cast<uint8_t>((byte & 0xF0u) | (best_q[j] & 0x0Fu));
                } else {
                    byte = static_cast<uint8_t>((byte & 0x0Fu) | ((best_q[j] & 0x0Fu) << 4));
                }
            }
        }

        pack_q4_K_scales(sc_out, m_out, dst.scales);
    }
}

void dequantize_row_q4_K(const block_q4_K* x, float* y, int element_count) {
    const int block_count = element_count / QK_K;

    for (int b = 0; b < block_count; ++b) {
        const block_q4_K& src = x[b];
        float* dst = y + static_cast<ptrdiff_t>(b) * QK_K;

        const float d = fp16_to_fp32(src.d);
        const float dmin = fp16_to_fp32(src.dmin);
        int8_t sc[8];
        int8_t m[8];
        unpack_q4_K_scales(src.scales, sc, m);

        for (int g = 0; g < 4; ++g) {
            for (int j = 0; j < 32; ++j) {
                const uint8_t byte = src.qs[g * 32 + j];
                const int q_lo = byte & 0x0Fu;
                const int q_hi = (byte >> 4) & 0x0Fu;

                const int s_lo = 2 * g;
                const int s_hi = 2 * g + 1;

                dst[64 * g + j]      = d * static_cast<float>(sc[s_lo]) * static_cast<float>(q_lo)
                                       - dmin * static_cast<float>(unsigned_6(m[s_lo]));
                dst[64 * g + 32 + j] = d * static_cast<float>(sc[s_hi]) * static_cast<float>(q_hi)
                                       - dmin * static_cast<float>(unsigned_6(m[s_hi]));
            }
        }
    }
}

float vec_dot_q4_K_q8_K(const block_q4_K* w, const block_q8_K* a) {
    const float d = fp16_to_fp32(w->d);
    const float dmin = fp16_to_fp32(w->dmin);
    int8_t sc[8];
    int8_t m[8];
    unpack_q4_K_scales(w->scales, sc, m);

    float sumf = 0.0f;

    for (int s = 0; s < 8; ++s) {
        const int group = s / 2;
        const int plane = s % 2;
        int64_t isum = 0;

        for (int j = 0; j < 32; ++j) {
            const uint8_t byte = w->qs[group * 32 + j];
            const int q = plane == 0 ? (byte & 0x0Fu) : ((byte >> 4) & 0x0Fu);
            isum += static_cast<int64_t>(q) * static_cast<int64_t>(a->qs[32 * s + j]);
        }

        // bsums stores two consecutive 16-element activation sums per sub-block.
        const int32_t activation_sum =
            static_cast<int32_t>(a->bsums[2 * s]) + static_cast<int32_t>(a->bsums[2 * s + 1]);

        sumf += d * static_cast<float>(sc[s]) * static_cast<float>(isum)
                - dmin * static_cast<float>(unsigned_6(m[s])) *
                      static_cast<float>(activation_sum);
    }

    return sumf * a->d;
}

}  // namespace kquant
