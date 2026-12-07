#pragma once

#include <cstddef>
#include <cstdint>

#include "kquant/blocks.hpp"
#include "kquant/half.hpp"

// Embeddable Q4_K / Q6_K / Q8_K quantization kernels.
//
// All row-level routines consume/produce whole super-blocks: the element count
// must be a multiple of QK_K (256). Quantization takes a contiguous FP32 row
// and writes one packed block per 256 elements; dequantization reverses it.
// The fused dot products operate on one weight block and one activation block
// covering the same 256 positions and accumulate into a single FP32 result.
namespace kquant {

// --- Q8_K activation quantization / dequantization -------------------------
void quantize_row_q8_K(const float* x, block_q8_K* y, int element_count);
void dequantize_row_q8_K(const block_q8_K* x, float* y, int element_count);

// --- Q4_K weight quantization / dequantization ------------------------------
void quantize_row_q4_K(const float* x, block_q4_K* y, int element_count);
void dequantize_row_q4_K(const block_q4_K* x, float* y, int element_count);

// --- Q6_K weight quantization / dequantization ------------------------------
void quantize_row_q6_K(const float* x, block_q6_K* y, int element_count);
void dequantize_row_q6_K(const block_q6_K* x, float* y, int element_count);

// --- Fused integer dot products against a Q8_K activation block -------------
// Result equals (up to FP16 scale rounding) the FP32 reference dot product of
// the dequantized weight and activation rows.
float vec_dot_q4_K_q8_K(const block_q4_K* w, const block_q8_K* a);
float vec_dot_q6_K_q8_K(const block_q6_K* w, const block_q8_K* a);

// --- 6-bit scale helpers (exposed for direct layout testing) ----------------
// Unpack the 12-byte split-packed scales[] array of a Q4_K block into eight
// sign-extended sc values and eight sign-extended m values (sub-block order).
void unpack_q4_K_scales(const uint8_t scales[12], int8_t sc[8], int8_t m[8]);

// Inverse of unpack_q4_K_scales: pack eight 6-bit sc and eight 6-bit m values
// (values are masked to six bits and sign-extended on unpack).
void pack_q4_K_scales(const int8_t sc[8], const int8_t m[8], uint8_t scales[12]);

}  // namespace kquant
