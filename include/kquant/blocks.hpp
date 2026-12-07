#pragma once

#include <cstdint>

// GGUF K-Quant super-block byte layouts (256 elements per super-block).
// The structures below use only naturally aligned 1/2-byte members so their
// size equals the packed GGUF type size without any compiler padding pragmas;
// static_asserts in the implementation and tests prove the exact sizes.
namespace kquant {

inline constexpr int QK_K = 256;  // elements per super-block

// ---------------------------------------------------------------------------
// Q4_K weight super-block: 144 bytes / 256 elements (4.5 bits per element)
//
//   d, dmin : FP16 global scale and minimum-offset scale
//   scales  : 12 bytes holding 8 (sc, m) pairs, each value stored in 6 bits
//             with the legacy split high-2-bit packing described in ggml.
//   qs      : 128 bytes of 4-bit nibbles, two nibble planes per 64 elements.
//
// Dequantization: x = d * sc * q - dmin * m
// ---------------------------------------------------------------------------
struct block_q4_K {
    uint16_t d;          // FP16 scale
    uint16_t dmin;       // FP6 offset scale (stored as a positive FP16 value)
    uint8_t  scales[12]; // packed 6-bit sc/m values
    uint8_t  qs[128];    // packed 4-bit weights
};

// ---------------------------------------------------------------------------
// Q6_K weight super-block: 210 bytes / 256 elements (6.5625 bits per element)
//
//   ql     : low  4 bits of every signed 6-bit weight (128 bytes, nibble planes)
//   qh     : high 2 bits of every signed 6-bit weight (64 bytes, 4 per byte)
//   scales : one int8 scale per 16-element sub-block (16 sub-blocks)
//   d      : FP16 global scale
//
// Weight reconstruction: q = (scaled 6-bit signed value) - 32.
// ---------------------------------------------------------------------------
struct block_q6_K {
    uint8_t  ql[QK_K / 2];      // 128 bytes
    uint8_t  qh[QK_K / 4];      //  64 bytes
    int8_t   scales[QK_K / 16]; //  16 bytes
    uint16_t d;                 // FP16 scale, 2 bytes
};

// ---------------------------------------------------------------------------
// Q8_K activation super-block: 292 bytes / 256 elements (9.125 bits per element)
//
//   d     : FP32 global scale
//   qs    : signed 8-bit activations
//   bsums : sums of qs within each consecutive group of 16 elements, used by
//           the fused dot-product offset term.
// ---------------------------------------------------------------------------
struct block_q8_K {
    float    d;
    int8_t   qs[QK_K];          // 256 bytes
    int16_t  bsums[QK_K / 16];  //  32 bytes
};

// Byte sizes mandated by the GGUF specification.
inline constexpr int BLOCK_Q4_K_SIZE = 144;
inline constexpr int BLOCK_Q6_K_SIZE = 210;
inline constexpr int BLOCK_Q8_K_SIZE = 292;

}  // namespace kquant
