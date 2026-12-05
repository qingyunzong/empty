# FlashAttention-2 C++17 Core

A dependency-free, embeddable C++17 implementation of tiled FlashAttention-2
forward and backward kernels. The library uses row-major tensors of shape
`[N, D]`, online softmax for the forward pass, and recomputed tiled
attention probabilities in the backward pass. It depends only on the C++
standard library.

## Files

- `include/flash_attention/flash_attention.hpp`: header-only core API and
  tiled kernels.
- `src/flash_attention.cpp`: explicit `float` and `double` instantiations for
  the static `flash_attention_core` library target.
- `tests/test_flash_attention.cpp`: double-precision oracle comparison,
  finite-difference gradients, mask/block-boundary tests, extreme-value
  tests, float path, and API validation.
- `CMakeLists.txt`: builds the header-only interface target and the CTest
  executable with `-Wall -Wextra -Wconversion -Werror`.

## Build and Test

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel
ctest --test-dir build --output-on-failure
```

The test suite currently covers 330 shape/mask/tile combinations plus
finite-difference checks for all `dQ`, `dK`, and `dV` elements. On the
development environment, the double-precision tiled kernels match the naive
`double` oracle to about `1e-15`; central finite differences agree to about
`2e-12`. The required acceptance threshold asserted by the tests is
maximum absolute error below `1e-5`.

## Data Layout and Scale

All Q, K, V, O, `dO`, `dQ`, `dK`, and `dV` arrays are row-major with shape
`[sequence_length, head_dimension]`. Different attention heads can be handled
by calling the API once per head with the corresponding base pointers and
`D`.

When `AttentionOptions::softmax_scale` is `0.0`, the kernel uses
`1 / sqrt(D)`. Any finite positive scale can also be supplied explicitly.

## Mask Semantics

`MaskConfig` supports composable index masks:

- `MaskConfig::none()`: all query/key pairs are valid.
- `MaskConfig::causal(offset = 0)`: valid when
  `key <= query + causal_offset`. The default offset uses local sequence
  coordinates, so the usual square causal mask is `key <= query`.
- `MaskConfig::sliding_window(radius)`: symmetric local window, valid when
  `abs(query - key) <= radius`.
- `MaskConfig::causal_sliding_window(distance)`: causal look-back window,
  valid when `query - distance <= key <= query`. The distance is the maximum
  backward index difference; distance `W` includes `W + 1` keys including the
  query position.

The block scheduler skips a Q/KV tile when geometry proves that it contains no
allowed pair. For a causal mask this includes tiles completely above the
causal diagonal. `TileStats` reports block counts, pair counts, and skipped
pair counts.

## Forward Algorithm

For each Q block, the kernel maintains per-row:

- `m_i`: running maximum logit,
- `l_i`: denominator of probabilities relative to `m_i`,
- `O_i`: unnormalized output accumulator.

For each K/V block it computes only a `B_r x B_c` score/probability tile and
applies the online rescaling:

```text
m_new = max(m_old, row_max(S_tile))
alpha = exp(m_old - m_new)
P_tile = exp(S_tile - m_new)
l_new = alpha * l_old + rowsum(P_tile)
O_new = alpha * O_old + P_tile * V_tile
L_i = m_new + log(l_new)
O_i = O_final / l_final
```

The implementation never allocates an `N_q x N_kv` score or probability
array. Temporary storage is bounded by tile and head-dimension buffers such
as `B_r * B_c`, `B_r * D`, and `B_c * D`.

## Backward Algorithm

The backward kernel first computes:

```text
D_i = sum_d dO[i, d] * O[i, d]
```

It then iterates K/V blocks in the outer loop and Q blocks in the inner
loop. For each tile it recomputes:

```text
P_ij = exp(S_ij - L_i)
dP_ij = sum_d dO[i, d] * V[k, d]
dS_ij = P_ij * (dP_ij - D_i)
dQ_i += scale * dS_tile * K_tile
dK_k += scale * dS_tile^T * Q_tile
dV_k += P_tile^T * dO_tile
```

Masked positions are assigned zero probability and skip all gradient
accumulation, so causal and sliding-window forbidden entries contribute
exactly zero.

## Embedding

The header is self-contained:

```cpp
#include "flash_attention/flash_attention.hpp"

using namespace flash_attention;

AttentionOptions options;
options.mask = MaskConfig::causal_sliding_window(4096);
options.tiles = TileConfig{64, 64};

ForwardResult<double> forward_result =
    forward(q.data(), k.data(), v.data(), n_q, n_kv, d, options);

BackwardResult<double> gradients = backward(
    q.data(), k.data(), v.data(),
    forward_result.output.data(),
    forward_result.logsumexp.data(),
    d_output.data(), n_q, n_kv, d, options);
```

For CMake integration, link the `flash_attention_core` interface target and
add `include/flash_attention` to the include path. The template also supports
`float`; `float` accumulates dot products and online statistics in `double`
before storing float outputs and gradients.

## Validation Coverage

- Non-divisible `N_q`, `N_kv`, and `D`, including tile sizes `1x1`, `2x3`,
  `3x2`, `4x4`, and irregular last blocks.
- No mask, square and offset causal masks, symmetric sliding windows, and
  causal sliding windows.
- Exact block-skip counts checked against a brute-force predicate.
- Forward `O` and `L` and backward `dQ`, `dK`, `dV`, and `D` compared with
  a standard `double` naive oracle.
- Central finite differences for every Q/K/V element on masked tiled cases.
- Large logits around `1e6` and finite `1e300`-scale products, with checks
  that outputs, LSE, and gradients remain finite.
- `float` API path compared with the double oracle under the `1e-5`
  acceptance bound.
- AddressSanitizer and UndefinedBehaviorSanitizer runs of the test binary.
