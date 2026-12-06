# NF4 QLoRA C++17 Runtime

A dependency-free C++17 library for QLoRA-style `NF4` block quantization,
double quantization of block scales, compact nibble packing, and fused
dequantization-matrix multiplication.

The implementation uses only the C++ standard library and builds with
`-Wall -Wextra -Wconversion -Werror`.

## Features

- Exact ordered 16-point QLoRA `NF4` lookup table: seven negative codes,
  exact `0.0`, and eight positive codes.
- Block-wise absolute-maximum normalization with default block size `64`.
- Correct tail-block lengths when the weight count is not a multiple of the
  block size.
- Zero-block handling with no division by zero and no `NaN`.
- Compact two-codes-per-byte nibble packing. The default layout stores the
  even index in the low nibble and the odd index in the high nibble; the
  opposite layout is also supported.
- Complete double quantization of primary `absmax` scales:
  per-group mean offset, symmetric signed-int8 codes `q_absmax`, and a
  per-group FP32 quantization step.
- Exact bit/parameter accounting for single and double quantization,
  including tail padding and actual packed bytes.
- `matmul_nf4(X, W_nf4)` decodes only one NF4 block at a time into a small
  temporary block buffer and accumulates dot products; it never materializes
  the complete FP32 weight matrix.
- Deterministic tests for NF4 MSE superiority, fused/explicit MatMul
  equivalence, double-quantization round trips, randomized shapes, tail
  blocks, zero blocks, and extreme finite outliers.

## Matrix Convention

All matrices are row-major.

- `X` has shape `[M, K]`.
- `W_nf4` has logical shape `[K, N]`.
- The result has shape `[M, N]`.

NF4 blocks are contiguous chunks of the flattened row-major weight storage.
A final block contains only the remaining weights.

The canonical API is in namespace `nf4`. The header also exports global
unqualified aliases such as `matmul_nf4`, `quantize_nf4`, and `NF4Tensor`.

## Build and Test

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
ctest --test-dir build --output-on-failure
./build/nf4_report
```

The CTest target runs 438 checks. The report executable prints reconstruction
MSE, compression accounting, and fused/explicit MatMul errors.

## Example

```cpp
#include "nf4/nf4.hpp"

#include <vector>

int main() {
    using namespace nf4;

    constexpr std::size_t M = 16;
    constexpr std::size_t K = 512;
    constexpr std::size_t N = 128;

    std::vector<float> X(M * K);
    std::vector<float> W(K * N);

    NF4Tensor w_nf4 = quantize_nf4_matrix(W.data(), K, N);
    std::vector<float> Y_fused =
        matmul_nf4(FloatMatrixView{X.data(), M, K}, w_nf4);

    std::vector<float> W_fp32 = w_nf4.dequantize();
    std::vector<float> Y_reference = matmul_float(
        FloatMatrixView{X.data(), M, K}, W_fp32.data(), K, N);

    DoubleQuantizedNF4 w_double =
        quantize_nf4_double_matrix(W.data(), K, N, QuantizeOptions{}, 256);
    std::vector<float> Y_double = matmul_nf4(X, w_double);
    std::vector<float> W_double = dequantize_double_nf4(w_double);

    CompressionStats stats =
        build_compression_stats(w_double.codes, &w_double.state);
    return 0;
}
```

For an alternative nibble order:

```cpp
QuantizeOptions options;
options.block_size = 64;
options.nibble_order = NibbleOrder::HighEvenLowOdd;

NF4Tensor q = quantize_nf4(W.data(), W.size(), options);
```

## Double Quantization Formula

For a group of at most `double_block_size = 256` primary scales `s_i`:

```text
mu   = mean(s_i)
c_i  = s_i - mu
d    = max(|c_i|) / 127
q_i  = clamp(round(c_i / d), -127, 127)
s_hat_i = mu + q_i * d
```

All runtime arithmetic uses FP32; the group mean is accumulated in `double`
to avoid unnecessary overflow for extreme scale values and is stored as
FP32.

## Bit Accounting

For an aligned tensor with `N` weights, block size `64`, and double block
size `256`:

Single NF4:

- NF4 codes: `4N` bits.
- FP32 `absmax` scales: `32 * N / 64 = 0.5N` bits.
- Total: `4.5N` bits/parameter.
- FP32 compression ratio: `32 / 4.5 = 7.111111x`.

Implemented complete double quantization:

- Packed NF4 codes: `4N` bits.
- Signed-int8 primary scale codes: `8 * N / 64 = 0.125N` bits.
- One FP32 mean offset and one FP32 step per 256-scale group:
  `64 * N / (64 * 256) = 0.00390625N` bits.
- Total: `4.12890625` bits/parameter.
- FP32 compression ratio: `32 / 4.12890625 = 7.750237x`.
- Total metadata overhead: `0.12890625` bits/parameter.

The QLoRA paper's rounded `0.127` metadata figure uses
`8/64 + 32/(64*256) = 0.126953125`, counting the int8 scale codes and one
FP32 second-level constant per group. This value is reported as
`paper_qlora_metadata_bits_per_parameter`. The library's complete centered
format explicitly stores both the mean offset and quantization step, so its
fully counted metadata is `0.12890625` bits/parameter.

Tail blocks, odd code counts, and actual packed byte storage are included in
`CompressionStats`; the aligned formulas above are the steady-state
reference.

## Validation Results

With the deterministic one-million-normal-weight test seed and block size 64:

- NF4 MSE: approximately `8.57e-3`.
- Uniform 16-level linear/INT4-style grid MSE: approximately `1.00e-2`.
- Signed `-8..7` INT4 block quantization MSE: approximately `9.80e-3`.
- Normalized E2M1 FP4 table MSE: approximately `1.12e-2`.

The test asserts NF4 is at least 10% better than the two uniform INT4-style
baselines and at least 15% better than the normalized FP4 table.

For the tested MatMul shapes, both single and double fused kernels match the
explicit dequantize-then-float-MatMul path with maximum absolute error `0`,
which is stricter than the required `< 1e-6`. Zero blocks, `1e30` outliers,
`FLT_MAX` tail values, odd lengths, and randomized block/shape combinations
produce finite outputs and pass AddressSanitizer/UBSan verification.

## Files

- `include/nf4/nf4.hpp`: public API, NF4 table, packing, and inline codecs.
- `include/nf4.h`: thin top-level include compatibility header.
- `src/nf4.cpp`: quantization, double quantization, MatMul, and accounting.
- `tests/test_nf4.cpp`: deterministic requirement and property tests.
- `examples/nf4_report.cpp`: executable numerical and compression report.
- `CMakeLists.txt`: strict-warning static library, tests, and example.
