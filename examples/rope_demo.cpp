// Minimal usage demo for the rope:: kernel. Builds the three modes, prints
// the YaRN frequency decomposition and verifies the key invariants at runtime.

#include "rope/rope.hpp"

#include <cmath>
#include <cstdio>
#include <vector>

using namespace rope;

int main() {
    const int head_dim = 128;
    const int rotary_dim = 128;

    Config standard;
    standard.head_dim = head_dim;
    standard.rotary_dim = rotary_dim;
    standard.mode = Mode::Standard;
    standard.layout = Layout::NeoX;

    Config ntk = standard;
    ntk.mode = Mode::NtkAware;
    ntk.scale = 8.0;
    ntk.original_window = 4096.0;
    const FrequencyInfo fn = compute_frequencies(ntk);
    std::printf("NTK-aware base: theta %.0f -> %.2f (kappa=%.1f, R/(R-2)=%.4f), "
                "lowest-pair freq ratio %.4f (expect ~1/s=%.4f)\n",
                ntk.theta, fn.effective_theta, ntk.scale,
                static_cast<double>(rotary_dim) / (rotary_dim - 2),
                fn.inv_freq[rotary_dim / 2 - 1] / fn.raw_inv_freq[rotary_dim / 2 - 1],
                1.0 / ntk.scale);

    Config yarn = standard;
    yarn.mode = Mode::YaRN;
    yarn.scale = 8.0;
    yarn.original_window = 4096.0;
    yarn.alpha = 1.0;
    yarn.beta = 32.0;

    const FrequencyInfo fy = compute_frequencies(yarn);
    std::printf("RoPE demo: R=%d H=%d theta=%.0f L_orig=%.0f s=%.1f\n",
                rotary_dim, head_dim, yarn.theta, yarn.original_window, yarn.scale);
    std::printf("YaRN mscale = %.6f (0.1*ln(s)+1)\n", fy.mscale);
    std::printf("%-6s %-12s %-12s %-10s %-10s\n",
                "pair", "lambda", "r=L/lambda", "gamma", "f_yarn/f0");
    for (int i : {0, 1, 8, 16, 24, 32, 48, 63}) {
        std::printf("%-6d %-12.2f %-12.4f %-10.4f %-10.4f\n",
                    i, fy.wavelength[i], fy.ratio[i], fy.gamma[i],
                    fy.inv_freq[i] / fy.raw_inv_freq[i]);
    }

    // Build a coefficient cache for a 64-token context and rotate one head.
    const Table<double> table = build_table<double>(yarn, 64);
    std::vector<double> x(head_dim, 0.0);
    for (int d = 0; d < head_dim; ++d) x[d] = std::sin(0.13 * d + 0.7);
    const double norm_before = std::sqrt(
        [&] { double s = 0; for (double v : x) s += v * v; return s; }());

    std::vector<double> rotated = x;
    rotate_head(rotated.data(), yarn, 17, table);
    double norm_after_sq = 0.0;
    for (double v : rotated) norm_after_sq += v * v;
    const double norm_after = std::sqrt(norm_after_sq);

    std::printf("\nSingle-head rotation at position 17 (YaRN temperature):\n");
    std::printf("  ||x|| = %.6f, ||R*x|| = %.6f, ratio = %.6f (mscale = %.6f)\n",
                norm_before, norm_after, norm_after / norm_before, table.mscale);

    // Relative displacement invariance between two positions.
    const Table<double> unit = build_table<double>(yarn, 128, false);
    std::vector<double> q(head_dim), k(head_dim);
    for (int d = 0; d < head_dim; ++d) {
        q[d] = std::cos(0.07 * d);
        k[d] = std::sin(0.11 * d + 0.4);
    }
    auto inner_at = [&](int p, int qpos) {
        std::vector<double> qr = q, kr = k;
        rotate_head(qr.data(), yarn, p, unit);
        rotate_head(kr.data(), yarn, qpos, unit);
        double acc = 0.0;
        for (int d = 0; d < head_dim; ++d) acc += qr[d] * kr[d];
        return acc;
    };
    const int delta = 5;
    const double v1 = inner_at(3, 3 + delta);
    const double v2 = inner_at(70, 70 + delta);
    std::printf("Relative-position inner product (delta=%d): %.10f vs %.10f "
                "-> %s\n", delta, v1, v2,
                std::fabs(v1 - v2) < 1e-9 ? "INVARIANT" : "MISMATCH");

    std::printf("\nModes available: %s, %s, %s; layouts: %s, %s\n",
                mode_name(Mode::Standard), mode_name(Mode::NtkAware),
                mode_name(Mode::YaRN), layout_name(Layout::NeoX),
                layout_name(Layout::GptJ));
    return 0;
}
