# kquant — embeddable Q4_K / Q6_K / Q8_K kernels (C++17, zero dependencies)

A self-contained inference-runtime tensor operator library implementing the
GGUF K-Quant 256-element super-blocks. Every routine uses only the C++17
standard library: no SIMD intrinsics, no third-party headers, no allocations
inside the kernels.

## Components

| File | Responsibility |
| --- | --- |
| `include/kquant/half.hpp` | Pure-integer IEEE 754 binary16 <-> binary32 conversion |
| `include/kquant/blocks.hpp` | Packed `block_q4_K` / `block_q6_K` / `block_q8_K` layouts |
| `include/kquant/kquant.hpp` | Public quantization, dequantization and dot-product API |
| `src/q4_k.cpp`, `src/q6_k.cpp`, `src/q8_k.cpp` | Row and fused-dot-product kernels |
| `tests/test_kquant.cpp` | Layout, FP16, packing, SQNR and dot-product test suite |

## FP16 conversion

`fp32_bits_to_fp16_bits` / `fp16_bits_to_fp32_bits` operate exclusively on
`uint32_t` / `uint16_t` bit patterns with integer shifts and masks. They cover:

- normal and subnormal numbers in both directions;
- round-to-nearest-even with explicit guard/round/sticky handling;
- overflow to signed infinity and signed-zero preservation;
- NaN propagation with a guaranteed quiet payload.

All 65536 binary16 values round-trip bit-exactly through binary32 (verified in
the test suite).

## Block layouts

- `block_q4_K` — 144 bytes / 256 elements. FP16 `d` and `dmin`, a 12-byte
  `scales[12]` region holding eight `(sc, m)` pairs in six bits each with the
  split high-2-bit borrow layout, and 128 bytes of 4-bit nibble planes.
  Reconstruction: `x = d * sc * q - dmin * m`.
- `block_q6_K` — 210 bytes / 256 elements. 128 bytes of low-4-bit planes
  (`ql`), 64 bytes of high-2-bit fields (`qh`), 16 int8 sub-block scales and an
  FP16 `d`. Weights are signed 6-bit values reconstructed with a `-32` offset.
- `block_q8_K` — 292 bytes / 256 elements. FP32 `d`, 256 int8 activations and
  16 int16 per-group sums (`bsums`) consumed by the Q4_K offset term.

Static assertions in both the library and the tests pin every struct size and
field offset to the GGUF specification.

## Fused dot products

`vec_dot_q4_K_q8_K` and `vec_dot_q6_K_q8_K` keep accumulation in 64-bit
integers and apply the FP16/FP32 scales once per super-block, matching the
reference integer kernel structure. The Q4_K kernel folds the `dmin * m`
offset through the Q8_K `bsums` activation sums instead of materializing the
dequantized weights.

## Build and test

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
ctest --test-dir build --output-on-failure
```

The test binary also runs standalone: `./build/kquant_tests`. It reports the
total number of checks and returns a non-zero exit code on any failure.
Observed accuracy on uniform random data is roughly 25 dB SQNR for Q4_K and
36 dB for Q6_K, with fused dot-product normalized error around 1e-3 and 1e-4.
