// rope.hpp — Embedded multi-mode Rotary Position Embedding (RoPE) kernel.
//
// C++17 standard library only. Header-only; all hot-path kernels are
// template functions over the scalar type (float / double) and operate on
// raw pointers with no allocation.
//
// Modes:
//   Mode::Standard  - vanilla RoPE, inv_freq[i] = theta^(-2i / rotary_dim)
//   Mode::NtkAware  - NTK-aware dynamic base-frequency scaling
//   Mode::YaRN      - YaRN NTK-by-parts ramp blend + attention temperature
//
// Pairing layouts:
//   Layout::NeoX - half-split (GPT-NeoX / LLaMA): pair (i, i + R/2)
//   Layout::GptJ - interleaved odd/even (GPT-J):      pair (2i, 2i + 1)
//
// Only the leading `rotary_dim` dimensions of each head are rotated; the
// remaining `head_dim - rotary_dim` dimensions are passed through untouched.

#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <stdexcept>
#include <vector>

namespace rope {

constexpr double kPi = 3.141592653589793238462643383279502884;
constexpr double kTwoPi = 2.0 * kPi;

enum class Mode {
    Standard = 0,
    NtkAware = 1,
    YaRN = 2,
};

enum class Layout {
    NeoX = 0,  // half-split pairing: indices (i, i + rotary_dim/2)
    GptJ = 1,  // interleaved pairing:      indices (2*i, 2*i + 1)
};

inline const char* mode_name(Mode mode) noexcept {
    switch (mode) {
        case Mode::Standard: return "standard";
        case Mode::NtkAware: return "ntk-aware";
        case Mode::YaRN: return "yarn";
    }
    return "unknown";
}

inline const char* layout_name(Layout layout) noexcept {
    switch (layout) {
        case Layout::NeoX: return "neox-half-split";
        case Layout::GptJ: return "gptj-interleaved";
    }
    return "unknown";
}

struct Config {
    int head_dim = 128;          // total per-head width H
    int rotary_dim = 128;       // rotated width R, even, 0 < R <= H
    double theta = 10000.0;     // RoPE base frequency
    Mode mode = Mode::Standard;
    Layout layout = Layout::NeoX;

    double scale = 1.0;                 // s >= 1 context extension factor
    double original_window = 2048.0;    // L_orig, training window length
    double alpha = 1.0;                 // YaRN low-r boundary (beta_slow)
    double beta = 32.0;                 // YaRN high-r boundary (beta_fast)
    int dynamic_length = 0;             // >0: current length for dynamic NTK

    void validate() const {
        if (head_dim <= 0) {
            throw std::invalid_argument("rope::Config: head_dim must be positive");
        }
        if (rotary_dim <= 0 || rotary_dim > head_dim) {
            throw std::invalid_argument("rope::Config: rotary_dim must satisfy 0 < rotary_dim <= head_dim");
        }
        if ((rotary_dim & 1) != 0) {
            throw std::invalid_argument("rope::Config: rotary_dim must be even");
        }
        if (!(theta > 1.0)) {
            throw std::invalid_argument("rope::Config: theta must be > 1");
        }
        if (!(scale >= 1.0)) {
            throw std::invalid_argument("rope::Config: scale s must be >= 1");
        }
        if (!(original_window > 0.0)) {
            throw std::invalid_argument("rope::Config: original_window L_orig must be > 0");
        }
        if (!(alpha > 0.0) || !(beta > 0.0)) {
            throw std::invalid_argument("rope::Config: YaRN boundaries alpha/beta must be > 0");
        }
        if (dynamic_length < 0) {
            throw std::invalid_argument("rope::Config: dynamic_length must be >= 0");
        }
    }
};

// Per-pair frequency analysis. Every vector has length pairs = rotary_dim/2,
// where pair index i follows the theta^(-2i/R) frequency convention.
struct FrequencyInfo {
    int rotary_dim = 0;
    int pairs = 0;
    double effective_theta = 10000.0;  // base after NTK scaling (diagnostic)
    double mscale = 1.0;               // YaRN attention temperature factor
    std::vector<double> inv_freq;       // synthesized angular frequency f_i
    std::vector<double> raw_inv_freq;   // f_i^0 = theta^(-2i/R), before blend
    std::vector<double> wavelength;     // lambda_i = 2*pi / f_i^0 (tokens)
    std::vector<double> ratio;          // r_i = L_orig / lambda_i
    std::vector<double> gamma;          // clamped linear ramp gamma(r_i)
};

// Clamped linear ramp of r between the low boundary alpha and high boundary
// beta. gamma = 0 for r <= alpha, gamma = 1 for r >= beta, linear between.
inline double yarn_gamma(double r, double alpha, double beta) noexcept {
    if (beta <= alpha) {
        return r >= alpha ? 1.0 : 0.0;
    }
    const double gamma = (r - alpha) / (beta - alpha);
    return std::max(0.0, std::min(1.0, gamma));
}

// YaRN attention temperature compensation: mscale = 0.1 * ln(s) + 1.
inline double yarn_mscale(double scale) noexcept {
    return 1.0 + 0.1 * std::log(scale);
}

// Extension ratio kappa used by NTK-aware dynamic base scaling.
// When dynamic_length is set it tracks the live sequence length
// (kappa = max(1, seq_len / L_orig)); otherwise the target factor s is used.
inline double ntk_extension_ratio(const Config& cfg) noexcept {
    if (cfg.dynamic_length > 0) {
        return std::max(1.0, static_cast<double>(cfg.dynamic_length) / cfg.original_window);
    }
    return cfg.scale;
}

// Compute the per-pair angular frequencies for the selected mode.
//
// Standard: f_i = theta^(-2i/R).
// NTK-Aware: theta_ntk = theta * kappa^(R/(R-2)), f_i = theta_ntk^(-2i/R).
//   The lowest-frequency pair is stretched by ~kappa while the highest
//   pair (i = 0, f = 1) is untouched.
// YaRN: r_i = L_orig * f_i^0 / (2*pi), gamma_i = ramp(r_i),
//   f_i = (1 - gamma_i) * (f_i^0 / s) + gamma_i * f_i^0,
//   mscale = 0.1*ln(s) + 1.
inline FrequencyInfo compute_frequencies(const Config& cfg) {
    cfg.validate();

    FrequencyInfo info;
    info.rotary_dim = cfg.rotary_dim;
    info.pairs = cfg.rotary_dim / 2;
    info.inv_freq.assign(info.pairs, 0.0);
    info.raw_inv_freq.assign(info.pairs, 0.0);
    info.wavelength.assign(info.pairs, 0.0);
    info.ratio.assign(info.pairs, 0.0);
    info.gamma.assign(info.pairs, 1.0);
    info.mscale = 1.0;

    double base_theta = cfg.theta;
    if (cfg.mode == Mode::NtkAware && cfg.rotary_dim > 2) {
        const double kappa = ntk_extension_ratio(cfg);
        const double exponent =
            static_cast<double>(cfg.rotary_dim) / static_cast<double>(cfg.rotary_dim - 2);
        base_theta = cfg.theta * std::pow(kappa, exponent);
    }
    info.effective_theta = base_theta;

    const double log_base = std::log(base_theta);
    const double log_theta = std::log(cfg.theta);

    for (int i = 0; i < info.pairs; ++i) {
        const double frac = (2.0 * static_cast<double>(i)) /
                            static_cast<double>(cfg.rotary_dim);
        const double f_ntk = std::exp(-frac * log_base);
        const double f0 = std::exp(-frac * log_theta);

        const double wavelength = kTwoPi / f0;
        const double ratio = cfg.original_window / wavelength;

        info.raw_inv_freq[i] = f0;
        info.wavelength[i] = wavelength;
        info.ratio[i] = ratio;

        double frequency = f_ntk;
        double gamma = 1.0;

        if (cfg.mode == Mode::YaRN) {
            gamma = yarn_gamma(ratio, cfg.alpha, cfg.beta);
            frequency = (1.0 - gamma) * (f0 / cfg.scale) + gamma * f0;
            info.mscale = yarn_mscale(cfg.scale);
        } else if (cfg.mode == Mode::Standard) {
            frequency = f0;
        }

        info.gamma[i] = gamma;
        info.inv_freq[i] = frequency;
    }

    return info;
}

// Precomputed cos/sin coefficient table shaped [seq_len][pairs].
// For YaRN the stored coefficients already include the mscale temperature
// factor (cos *= mscale, sin *= mscale), as required by the coefficient
// table contract. Use build_table(..., /*apply_temperature=*/false) for the
// unit-circle rotation coefficients.
template <typename T>
struct Table {
    int seq_len = 0;
    int pairs = 0;
    double mscale = 1.0;
    std::vector<T> cos;
    std::vector<T> sin;

    const T* cos_row(int position) const noexcept {
        return cos.data() + static_cast<std::size_t>(position) * pairs;
    }
    const T* sin_row(int position) const noexcept {
        return sin.data() + static_cast<std::size_t>(position) * pairs;
    }
};

template <typename T>
Table<T> build_table(const Config& cfg, int seq_len, bool apply_temperature = true) {
    cfg.validate();
    if (seq_len <= 0) {
        throw std::invalid_argument("rope::build_table: seq_len must be positive");
    }

    const FrequencyInfo info = compute_frequencies(cfg);
    Table<T> table;
    table.seq_len = seq_len;
    table.pairs = info.pairs;
    table.mscale = apply_temperature ? info.mscale : 1.0;

    const std::size_t count = static_cast<std::size_t>(seq_len) * info.pairs;
    table.cos.resize(count);
    table.sin.resize(count);

    const double temperature = table.mscale;
    for (int position = 0; position < seq_len; ++position) {
        const std::size_t row = static_cast<std::size_t>(position) * info.pairs;
        for (int i = 0; i < info.pairs; ++i) {
            const double angle = static_cast<double>(position) * info.inv_freq[i];
            table.cos[row + i] = static_cast<T>(temperature * std::cos(angle));
            table.sin[row + i] = static_cast<T>(temperature * std::sin(angle));
        }
    }
    return table;
}

// Fill one position's cos/sin rows (length pairs) on the fly. Useful for
// cache-less incremental decode of a single token. The rows include the
// YaRN mscale factor when the config selects YaRN.
template <typename T>
void build_position_row(const Config& cfg, int position, T* cos_row, T* sin_row) {
    cfg.validate();
    if (position < 0 || cos_row == nullptr || sin_row == nullptr) {
        throw std::invalid_argument("rope::build_position_row: bad position or output pointer");
    }
    const FrequencyInfo info = compute_frequencies(cfg);
    for (int i = 0; i < info.pairs; ++i) {
        const double angle = static_cast<double>(position) * info.inv_freq[i];
        cos_row[i] = static_cast<T>(info.mscale * std::cos(angle));
        sin_row[i] = static_cast<T>(info.mscale * std::sin(angle));
    }
}

// Apply the 2D rotation defined by (cos_v, sin_v) to one paired elements.
// The rotation convention is out0 = x0*c - x1*s, out1 = x0*s + x1*c.
template <typename T>
inline void rotate_pair_inplace(T* x0, T* x1, T cos_v, T sin_v) noexcept {
    const T value0 = *x0;
    const T value1 = *x1;
    *x0 = value0 * cos_v - value1 * sin_v;
    *x1 = value0 * sin_v + value1 * cos_v;
}

// Rotate one head vector in place using a precomputed coefficient row.
// x has at least rotary_dim elements; elements [rotary_dim, head_dim) are
// never accessed. rotary_dim must be even and cos_row/sin_row have
// rotary_dim/2 entries.
template <typename T>
inline void rotate_head_row(T* x, int rotary_dim, Layout layout,
                             const T* cos_row, const T* sin_row) noexcept {
    const int pairs = rotary_dim / 2;
    if (layout == Layout::NeoX) {
        const int half = pairs;
        for (int i = 0; i < pairs; ++i) {
            rotate_pair_inplace(x + i, x + i + half, cos_row[i], sin_row[i]);
        }
    } else {
        for (int i = 0; i < pairs; ++i) {
            rotate_pair_inplace(x + 2 * i, x + 2 * i + 1, cos_row[i], sin_row[i]);
        }
    }
}

// Rotate one head vector at `position` using a full cos/sin table.
template <typename T>
inline void rotate_head(T* x, const Config& cfg, int position,
                        const Table<T>& table) {
    if (position < 0 || position >= table.seq_len) {
        throw std::out_of_range("rope::rotate_head: position outside coefficient cache");
    }
    if (table.pairs != cfg.rotary_dim / 2) {
        throw std::invalid_argument("rope::rotate_head: table pairs do not match rotary_dim");
    }
    rotate_head_row(x, cfg.rotary_dim, cfg.layout,
                    table.cos_row(position), table.sin_row(position));
}

// Apply RoPE to a flattened token tensor.
//
// x has layout [num_tokens, num_heads, head_dim] row-major. `positions` has
// num_tokens absolute position ids and may be non-contiguous (variable-length
// batches packed together, or KV-cache offsets). Every head of every token
// is rotated with its token's position id; tail dimensions are passed through.
template <typename T>
void apply_rope_tokens(T* x, int num_tokens, int num_heads, int head_dim,
                       int rotary_dim, const int* positions,
                       const Table<T>& table, Layout layout) {
    if (num_tokens < 0 || num_heads <= 0 || head_dim <= 0) {
        throw std::invalid_argument("rope::apply_rope_tokens: bad tensor dimensions");
    }
    if (rotary_dim <= 0 || rotary_dim > head_dim || (rotary_dim & 1) != 0) {
        throw std::invalid_argument("rope::apply_rope_tokens: bad rotary_dim");
    }
    if (num_tokens > 0 && (x == nullptr || positions == nullptr)) {
        throw std::invalid_argument("rope::apply_rope_tokens: null data or positions");
    }
    if (table.pairs != rotary_dim / 2) {
        throw std::invalid_argument("rope::apply_rope_tokens: table pairs do not match rotary_dim");
    }

    const std::size_t token_stride = static_cast<std::size_t>(num_heads) * head_dim;
    for (int token = 0; token < num_tokens; ++token) {
        const int position = positions[token];
        if (position < 0 || position >= table.seq_len) {
            throw std::out_of_range("rope::apply_rope_tokens: position outside coefficient cache");
        }
        const T* cos_row = table.cos_row(position);
        const T* sin_row = table.sin_row(position);
        T* token_data = x + static_cast<std::size_t>(token) * token_stride;
        for (int head = 0; head < num_heads; ++head) {
            rotate_head_row(token_data + static_cast<std::size_t>(head) * head_dim,
                            rotary_dim, layout, cos_row, sin_row);
        }
    }
}

// Apply RoPE to a single decode token holding num_heads contiguous head
// vectors [num_heads, head_dim]. `position` is the absolute position aligned
// with the historical KV-cache offset (typically the current cache length).
// The rotation is performed in place.
template <typename T>
void apply_rope_decode(T* x_heads, int num_heads, int head_dim, int rotary_dim,
                       int position, const Table<T>& table, Layout layout) {
    if (num_heads <= 0 || head_dim <= 0) {
        throw std::invalid_argument("rope::apply_rope_decode: bad head dimensions");
    }
    if (rotary_dim <= 0 || rotary_dim > head_dim || (rotary_dim & 1) != 0) {
        throw std::invalid_argument("rope::apply_rope_decode: bad rotary_dim");
    }
    if (x_heads == nullptr) {
        throw std::invalid_argument("rope::apply_rope_decode: null data");
    }
    if (position < 0 || position >= table.seq_len) {
        throw std::out_of_range("rope::apply_rope_decode: position outside coefficient cache");
    }
    if (table.pairs != rotary_dim / 2) {
        throw std::invalid_argument("rope::apply_rope_decode: table pairs do not match rotary_dim");
    }

    const T* cos_row = table.cos_row(position);
    const T* sin_row = table.sin_row(position);
    for (int head = 0; head < num_heads; ++head) {
        rotate_head_row(x_heads + static_cast<std::size_t>(head) * head_dim,
                        rotary_dim, layout, cos_row, sin_row);
    }
}

}  // namespace rope
