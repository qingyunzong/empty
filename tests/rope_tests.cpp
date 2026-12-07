// Comprehensive C++17 tests for the rope:: kernel.
// Self-contained: no third-party framework, standard library only.

#include "rope/rope.hpp"

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <functional>
#include <random>
#include <string>
#include <vector>

using namespace rope;

namespace {

int g_checks = 0;
int g_failures = 0;
int g_case_failures = 0;

void report_failure(const char* file, int line, const std::string& message) {
    ++g_failures;
    ++g_case_failures;
    std::printf("    [FAIL] %s:%d %s\n", file, line, message.c_str());
}

#define CHECK_TRUE(cond)                                                          \
    do {                                                                          \
        ++g_checks;                                                               \
        if (!(cond)) {                                                            \
            report_failure(__FILE__, __LINE__, std::string("CHECK_TRUE(" #cond ")")); \
        }                                                                         \
    } while (0)

#define CHECK_NEAR(a, b, eps)                                                     \
    do {                                                                          \
        const double rope_lhs_ = static_cast<double>(a);                          \
        const double rope_rhs_ = static_cast<double>(b);                          \
        const double rope_eps_ = static_cast<double>(eps);                        \
        ++g_checks;                                                               \
        if (std::fabs(rope_lhs_ - rope_rhs_) > rope_eps_) {                       \
            char rope_buf_[256];                                                  \
            std::snprintf(rope_buf_, sizeof(rope_buf_),                           \
                           "CHECK_NEAR(%s, %s, %g): %.17g vs %.17g, diff %.3g", \
                           #a, #b, rope_eps_, rope_lhs_, rope_rhs_,              \
                           std::fabs(rope_lhs_ - rope_rhs_));                     \
            report_failure(__FILE__, __LINE__, rope_buf_);                        \
        }                                                                         \
    } while (0)

template <typename F>
void check_throws(F&& fn) {
    bool threw = false;
    try {
        fn();
    } catch (const std::exception&) {
        threw = true;
    }
    CHECK_TRUE(threw);
}

bool close_vec(const std::vector<double>& a, const std::vector<double>& b,
               double eps) {
    if (a.size() != b.size()) return false;
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (std::fabs(a[i] - b[i]) > eps) return false;
    }
    return true;
}

// Deterministic pseudo-random uniform vector in [-1, 1].
std::vector<double> random_vector(int size, std::uint64_t seed) {
    std::mt19937_64 rng(seed);
    std::uniform_real_distribution<double> dist(-1.0, 1.0);
    std::vector<double> values(static_cast<std::size_t>(size));
    for (double& value : values) value = dist(rng);
    return values;
}

// Independent reference YaRN frequency construction straight from the spec.
std::vector<double> reference_yarn_freqs(const Config& cfg) {
    const int pairs = cfg.rotary_dim / 2;
    std::vector<double> freqs(pairs);
    const double two_pi = 2.0 * std::acos(-1.0);
    for (int i = 0; i < pairs; ++i) {
        const double inv_freq =
            std::pow(cfg.theta, -2.0 * static_cast<double>(i) / cfg.rotary_dim);
        const double wavelength = two_pi / inv_freq;
        const double r = cfg.original_window / wavelength;
        double gamma = (r - cfg.alpha) / (cfg.beta - cfg.alpha);
        gamma = std::max(0.0, std::min(1.0, gamma));
        freqs[i] = (1.0 - gamma) * (inv_freq / cfg.scale) + gamma * inv_freq;
    }
    return freqs;
}

// Reference rotation of one head with explicit per-pair angles (double).
void reference_rotate(std::vector<double>& x, int rotary_dim, Layout layout,
                      const std::vector<double>& angles) {
    const int pairs = rotary_dim / 2;
    for (int i = 0; i < pairs; ++i) {
        const double c = std::cos(angles[i]);
        const double s = std::sin(angles[i]);
        int a = 0;
        int b = 0;
        if (layout == Layout::NeoX) {
            a = i;
            b = i + pairs;
        } else {
            a = 2 * i;
            b = 2 * i + 1;
        }
        const double xa = x[static_cast<std::size_t>(a)];
        const double xb = x[static_cast<std::size_t>(b)];
        x[static_cast<std::size_t>(a)] = xa * c - xb * s;
        x[static_cast<std::size_t>(b)] = xa * s + xb * c;
    }
}

double dot(const std::vector<double>& a, const std::vector<double>& b) {
    double sum = 0.0;
    for (std::size_t i = 0; i < a.size(); ++i) sum += a[i] * b[i];
    return sum;
}

double norm_sq(const std::vector<double>& x) { return dot(x, x); }

using TestFn = void (*)();

struct TestEntry {
    const char* tag;
    const char* name;
    TestFn fn;
};

void run_case(const TestEntry& entry) {
    g_case_failures = 0;
    const int checks_before = g_checks;
    std::printf("\n== %s | %s ==\n", entry.tag, entry.name);
    entry.fn();
    if (g_case_failures == 0) {
        std::printf("    [PASS] %d assertions\n", g_checks - checks_before);
    } else {
        std::printf("    [FAIL] %d assertion(s)\n", g_case_failures);
    }
}

// ---------------------------------------------------------------------------
// Individual test cases
// ---------------------------------------------------------------------------

void test_config_validation() {
    Config cfg;
    cfg.head_dim = 64;
    cfg.rotary_dim = 64;
    CHECK_TRUE((cfg.validate(), true));

    Config bad_odd = cfg;
    bad_odd.rotary_dim = 63;
    check_throws([&] { bad_odd.validate(); });

    Config bad_partial = cfg;
    bad_partial.rotary_dim = 96;
    check_throws([&] { bad_partial.validate(); });

    Config bad_theta = cfg;
    bad_theta.theta = 0.5;
    check_throws([&] { bad_theta.validate(); });

    Config bad_scale = cfg;
    bad_scale.mode = Mode::YaRN;
    bad_scale.scale = 0.5;
    check_throws([&] { bad_scale.validate(); });

    Config bad_window = cfg;
    bad_window.original_window = 0.0;
    check_throws([&] { bad_window.validate(); });

    Config bad_bounds = cfg;
    bad_bounds.alpha = 5.0;
    bad_bounds.beta = 1.0;
    CHECK_TRUE((bad_bounds.validate(), true));  // equal/order handled as step

    Table<double> table;
    check_throws([&] { build_table<double>(cfg, 0); });
    check_throws([&] {
        std::vector<double> data(8, 0.0);
        apply_rope_decode(data.data(), 1, 8, 8, -1, table, Layout::NeoX);
    });
}

void test_standard_frequency_and_table() {
    Config cfg;
    cfg.head_dim = 8;
    cfg.rotary_dim = 8;
    cfg.theta = 10000.0;
    cfg.mode = Mode::Standard;

    const FrequencyInfo info = compute_frequencies(cfg);
    CHECK_TRUE(info.pairs == 4);
    CHECK_NEAR(info.mscale, 1.0, 1e-15);
    CHECK_NEAR(info.inv_freq[0], 1.0, 1e-15);

    for (int i = 0; i < 4; ++i) {
        const double expected = std::pow(10000.0, -2.0 * i / 8.0);
        CHECK_NEAR(info.inv_freq[i], expected, 1e-14);
        CHECK_NEAR(info.raw_inv_freq[i], expected, 1e-14);
        CHECK_NEAR(info.wavelength[i], 2.0 * std::acos(-1.0) / expected, 1e-10);
    }

    const Table<double> table = build_table<double>(cfg, 6);
    CHECK_TRUE(table.seq_len == 6);
    CHECK_TRUE(table.pairs == 4);
    CHECK_NEAR(table.mscale, 1.0, 1e-15);
    for (int pos = 0; pos < 6; ++pos) {
        for (int i = 0; i < 4; ++i) {
            const double angle = pos * info.inv_freq[i];
            CHECK_NEAR(table.cos[static_cast<std::size_t>(pos) * 4 + i],
                       std::cos(angle), 1e-14);
            CHECK_NEAR(table.sin[static_cast<std::size_t>(pos) * 4 + i],
                       std::sin(angle), 1e-14);
        }
    }

    // Position row builder agrees with the cached table.
    std::vector<double> cos_row(4), sin_row(4);
    build_position_row<double>(cfg, 4, cos_row.data(), sin_row.data());
    for (int i = 0; i < 4; ++i) {
        CHECK_NEAR(cos_row[i], table.cos_row(4)[i], 1e-14);
        CHECK_NEAR(sin_row[i], table.sin_row(4)[i], 1e-14);
    }
}

// REQ: s = 1 degeneration equivalence across all modes and layouts.
void test_s1_degeneration() {
    const int dims[] = {16, 64, 128};
    for (int R : dims) {
        Config base;
        base.head_dim = R;
        base.rotary_dim = R;
        base.theta = 10000.0;
        base.original_window = 2048.0;
        base.alpha = 1.0;
        base.beta = 32.0;
        base.scale = 1.0;

        Config standard = base;
        standard.mode = Mode::Standard;
        Config yarn = base;
        yarn.mode = Mode::YaRN;

        const FrequencyInfo fs = compute_frequencies(standard);
        const FrequencyInfo fy = compute_frequencies(yarn);
        CHECK_NEAR(fy.mscale, 1.0, 1e-15);
        CHECK_TRUE(close_vec(fy.inv_freq, fs.inv_freq, 1e-12));
        CHECK_TRUE(close_vec(fy.raw_inv_freq, fs.raw_inv_freq, 1e-12));

        const Table<double> ts = build_table<double>(standard, 40);
        const Table<double> ty = build_table<double>(yarn, 40);
        CHECK_TRUE(close_vec(ty.cos, ts.cos, 1e-12));
        CHECK_TRUE(close_vec(ty.sin, ts.sin, 1e-12));

        // NTK-aware with s = 1 also collapses to standard.
        Config ntk = base;
        ntk.mode = Mode::NtkAware;
        const FrequencyInfo fn = compute_frequencies(ntk);
        CHECK_TRUE(close_vec(fn.inv_freq, fs.inv_freq, 1e-12));
        const Table<double> tn = build_table<double>(ntk, 40);
        CHECK_TRUE(close_vec(tn.cos, ts.cos, 1e-12));
        CHECK_TRUE(close_vec(tn.sin, ts.sin, 1e-12));

        // Layout must not change the coefficient table.
        Config yarn_gptj = yarn;
        yarn_gptj.layout = Layout::GptJ;
        const Table<double> tyj = build_table<double>(yarn_gptj, 40);
        CHECK_TRUE(close_vec(tyj.cos, ty.cos, 1e-15));
    }

    // s = 1 keeps equivalence even with degenerate ramp boundaries.
    Config yarn_step;
    yarn_step.head_dim = 32;
    yarn_step.rotary_dim = 32;
    yarn_step.mode = Mode::YaRN;
    yarn_step.scale = 1.0;
    yarn_step.alpha = 5.0;
    yarn_step.beta = 5.0;
    const Table<double> t_step = build_table<double>(yarn_step, 16);
    Config std_cfg = yarn_step;
    std_cfg.mode = Mode::Standard;
    const Table<double> t_std = build_table<double>(std_cfg, 16);
    CHECK_TRUE(close_vec(t_step.cos, t_std.cos, 1e-12));
    CHECK_TRUE(close_vec(t_step.sin, t_std.sin, 1e-12));
}

// REQ: exact YaRN frequency / ratio / ramp / mscale computation.
void test_yarn_formula_fidelity() {
    Config cfg;
    cfg.head_dim = 128;
    cfg.rotary_dim = 128;
    cfg.theta = 10000.0;
    cfg.mode = Mode::YaRN;
    cfg.scale = 8.0;
    cfg.original_window = 2048.0;
    cfg.alpha = 1.0;
    cfg.beta = 32.0;

    const FrequencyInfo info = compute_frequencies(cfg);
    const std::vector<double> ref = reference_yarn_freqs(cfg);
    CHECK_TRUE(close_vec(info.inv_freq, ref, 1e-12));

    const double expected_mscale = 1.0 + 0.1 * std::log(8.0);
    CHECK_NEAR(info.mscale, expected_mscale, 1e-15);
    CHECK_NEAR(yarn_mscale(1.0), 1.0, 1e-15);

    const double two_pi = 2.0 * std::acos(-1.0);
    for (int i = 0; i < info.pairs; ++i) {
        const double f0 = std::pow(10000.0, -2.0 * i / 128.0);
        const double lambda = two_pi / f0;
        const double r = 2048.0 / lambda;
        const double gamma = yarn_gamma(r, 1.0, 32.0);
        CHECK_NEAR(info.raw_inv_freq[i], f0, 1e-14);
        CHECK_NEAR(info.wavelength[i], lambda, 1e-9);
        CHECK_NEAR(info.ratio[i], r, 1e-12);
        CHECK_NEAR(info.gamma[i], gamma, 1e-14);
        CHECK_TRUE(info.gamma[i] >= 0.0 && info.gamma[i] <= 1.0);

        // Spec blend, evaluated independently.
        const double blended = (1.0 - gamma) * (f0 / 8.0) + gamma * f0;
        CHECK_NEAR(info.inv_freq[i], blended, 1e-12);
    }

    // Band structure: high-r pairs keep f0, low-r pairs get f0/s.
    bool seen_transition = false;
    for (int i = 0; i < info.pairs; ++i) {
        if (info.ratio[i] >= 32.0) {
            CHECK_NEAR(info.gamma[i], 1.0, 1e-15);
            CHECK_NEAR(info.inv_freq[i], info.raw_inv_freq[i], 1e-14);
        }
        if (info.ratio[i] <= 1.0) {
            CHECK_NEAR(info.gamma[i], 0.0, 1e-15);
            CHECK_NEAR(info.inv_freq[i], info.raw_inv_freq[i] / 8.0, 1e-14);
        }
        if (info.gamma[i] > 0.0 && info.gamma[i] < 1.0) seen_transition = true;
    }
    CHECK_TRUE(seen_transition);

    // gamma is monotone non-increasing with pair index (r decreases with i).
    for (int i = 1; i < info.pairs; ++i) {
        CHECK_TRUE(info.gamma[i - 1] + 1e-15 >= info.gamma[i]);
    }

    // Headline anchor values (from the canonical YaRN parameter set).
    CHECK_NEAR(info.ratio[0], 2048.0 * 1.0 / two_pi, 1e-9);
    CHECK_NEAR(info.inv_freq[63], 1.1547819847e-4 / 8.0, 1e-12);
}

// REQ: gamma ramp and the blended frequency are continuous at boundaries.
void test_boundary_continuity() {
    const double alpha = 1.0;
    const double beta = 32.0;

    CHECK_NEAR(yarn_gamma(alpha, alpha, beta), 0.0, 1e-15);
    CHECK_NEAR(yarn_gamma(beta, alpha, beta), 1.0, 1e-15);
    CHECK_NEAR(yarn_gamma(0.0, alpha, beta), 0.0, 1e-15);
    CHECK_NEAR(yarn_gamma(1000.0, alpha, beta), 1.0, 1e-15);
    CHECK_NEAR(yarn_gamma(16.5, alpha, beta), (16.5 - 1.0) / 31.0, 1e-15);

    // Dense sweep: the ramp has no jumps and its slope is exactly 1/(b-a).
    const int samples = 100000;
    double previous = yarn_gamma(0.0, alpha, beta);
    for (int k = 1; k <= samples; ++k) {
        const double r = beta * static_cast<double>(k) / samples;
        const double g = yarn_gamma(r, alpha, beta);
        CHECK_TRUE(g + 1e-12 >= previous);
        const double step = beta / samples;
        CHECK_TRUE(std::fabs(g - previous) <= step / (beta - alpha) + 1e-12);
        previous = g;
    }

    // One-sided continuity right at the clamp knots.
    const double eps = 1e-9;
    CHECK_NEAR(yarn_gamma(alpha - eps, alpha, beta), 0.0, 1e-15);
    CHECK_NEAR(yarn_gamma(alpha + eps, alpha, beta), eps / (beta - alpha), 1e-12);
    CHECK_NEAR(yarn_gamma(beta - eps, alpha, beta), 1.0 - eps / (beta - alpha), 1e-12);
    CHECK_NEAR(yarn_gamma(beta + eps, alpha, beta), 1.0, 1e-15);

    // The spec blend f(r) = (1-gamma(r))*(f0/s) + gamma(r)*f0 is continuous
    // in r across both clamp boundaries (no frequency jump).
    const double f0 = 0.0123456789;
    const double s = 4.0;
    auto blend = [&](double r) {
        const double g = yarn_gamma(r, alpha, beta);
        return (1.0 - g) * (f0 / s) + g * f0;
    };
    // Inside the ramp the blend is linear in r with this exact slope.
    const double blend_slope = f0 * (1.0 - 1.0 / s) / (beta - alpha);
    const double left_of_alpha = blend(alpha - 1e-6);
    const double at_alpha = blend(alpha);
    const double right_of_alpha = blend(alpha + 1e-6);
    const double left_of_beta = blend(beta - 1e-6);
    const double at_beta = blend(beta);
    const double right_of_beta = blend(beta + 1e-6);
    CHECK_NEAR(blend(beta), f0, 1e-15);
    CHECK_NEAR(blend(0.0), f0 / s, 1e-15);
    // Clamped outer sides are flat and meet the knot values exactly.
    CHECK_NEAR(at_alpha - left_of_alpha, 0.0, 1e-15);
    CHECK_NEAR(right_of_beta - at_beta, 0.0, 1e-15);
    // Crossing each knot from inside the ramp follows the analytic slope,
    // i.e. the function is continuous with no jump at alpha/beta.
    CHECK_NEAR(right_of_alpha - at_alpha, blend_slope * 1e-6, 1e-14);
    CHECK_NEAR(at_beta - left_of_beta, blend_slope * 1e-6, 1e-14);
    // A finer sweep confirms the finite-difference slope is stable.
    CHECK_NEAR(blend(alpha + 1e-9) - at_alpha, blend_slope * 1e-9, 1e-16);
    CHECK_NEAR(at_beta - blend(beta - 1e-9), blend_slope * 1e-9, 1e-16);

    // Degenerate alpha == beta collapses to a continuous-ish step without NaN.
    CHECK_NEAR(yarn_gamma(4.999, 5.0, 5.0), 0.0, 1e-15);
    CHECK_NEAR(yarn_gamma(5.0, 5.0, 5.0), 1.0, 1e-15);
    CHECK_NEAR(yarn_gamma(5.001, 5.0, 5.0), 1.0, 1e-15);
}

void test_pair_rotation_analytic() {
    const double c = std::cos(rope::kPi / 3.0);
    const double s = std::sin(rope::kPi / 3.0);

    for (Layout layout : {Layout::NeoX, Layout::GptJ}) {
        std::vector<double> x = {1.0, 0.0};
        rotate_head_row(x.data(), 2, layout, &c, &s);
        CHECK_NEAR(x[0], 0.5, 1e-14);
        CHECK_NEAR(x[1], std::sqrt(3.0) / 2.0, 1e-14);

        std::vector<double> y = {0.0, 1.0};
        rotate_head_row(y.data(), 2, layout, &c, &s);
        CHECK_NEAR(y[0], -std::sqrt(3.0) / 2.0, 1e-14);
        CHECK_NEAR(y[1], 0.5, 1e-14);

        // Inverse rotation restores the input.
        const double neg_s = -s;
        rotate_head_row(x.data(), 2, layout, &c, &neg_s);
        CHECK_NEAR(x[0], 1.0, 1e-14);
        CHECK_NEAR(x[1], 0.0, 1e-14);
    }
}

// REQ: rotation is orthogonal and preserves vector norm for both layouts,
// partial rotary dimensions and all modes (unit-circle coefficients).
void test_orthogonality_and_norm() {
    const int head_dims[] = {8, 12, 16, 32};
    const int rotary_dims[] = {2, 6, 8, 16, 32};
    const Layout layouts[] = {Layout::NeoX, Layout::GptJ};
    const Mode modes[] = {Mode::Standard, Mode::NtkAware, Mode::YaRN};
    std::uint64_t seed = 12345;

    for (Layout layout : layouts) {
        for (Mode mode : modes) {
            for (int H : head_dims) {
                for (int R : rotary_dims) {
                    if (R > H) continue;
                    Config cfg;
                    cfg.head_dim = H;
                    cfg.rotary_dim = R;
                    cfg.layout = layout;
                    cfg.mode = mode;
                    cfg.scale = 4.0;
                    cfg.original_window = 2048.0;
                    cfg.dynamic_length = (mode == Mode::NtkAware ? 4096 : 0);

                    // Unit-circle table: isolates the rotation geometry from
                    // the YaRN mscale temperature gain.
                    const Table<double> table = build_table<double>(cfg, 128, false);

                    for (int position : {0, 1, 7, 42, 127}) {
                        std::vector<double> x = random_vector(H, seed++);
                        const double before = std::sqrt(norm_sq(x));
                        const std::vector<double> original = x;

                        rotate_head(x.data(), cfg, position, table);

                        const double after = std::sqrt(norm_sq(x));
                        CHECK_NEAR(after / before, 1.0, 1e-11);

                        // Per-pair squared norm is conserved.
                        for (int i = 0; i < R / 2; ++i) {
                            int a = (layout == Layout::NeoX) ? i : 2 * i;
                            int b = (layout == Layout::NeoX) ? i + R / 2 : 2 * i + 1;
                            const double pair_before =
                                original[a] * original[a] + original[b] * original[b];
                            const double pair_after = x[a] * x[a] + x[b] * x[b];
                            CHECK_NEAR(pair_after, pair_before, 1e-11);
                        }

                        // Untouched tail dimensions are bit-preserved.
                        for (int d = R; d < H; ++d) {
                            CHECK_TRUE(x[d] == original[d]);
                        }
                    }
                }
            }
        }
    }

    // YaRN temperature table scales the (fully rotary) norm by exactly mscale
    // while the underlying direction remains a pure rotation.
    {
        Config cfg;
        cfg.head_dim = 16;
        cfg.rotary_dim = 16;
        cfg.mode = Mode::YaRN;
        cfg.scale = 4.0;
        const Table<double> scaled = build_table<double>(cfg, 32, true);
        CHECK_NEAR(scaled.mscale, yarn_mscale(4.0), 1e-15);

        std::vector<double> x = random_vector(16, 999);
        const double before = std::sqrt(norm_sq(x));
        rotate_head(x.data(), cfg, 11, scaled);
        const double after = std::sqrt(norm_sq(x));
        CHECK_NEAR(after / before, scaled.mscale, 1e-10);

        // Coefficient table itself obeys cos^2 + sin^2 = mscale^2.
        for (int i = 0; i < 8; ++i) {
            const double c = scaled.cos_row(11)[i];
            const double s = scaled.sin_row(11)[i];
            CHECK_NEAR(c * c + s * s, scaled.mscale * scaled.mscale, 1e-12);
        }
    }

    // float scalar path preserves norms at float tolerance.
    {
        Config cfg;
        cfg.head_dim = 16;
        cfg.rotary_dim = 16;
        cfg.layout = Layout::GptJ;
        cfg.mode = Mode::YaRN;
        cfg.scale = 2.0;
        const Table<float> table = build_table<float>(cfg, 64, false);
        std::vector<float> x(16);
        std::mt19937 rng(7);
        std::uniform_real_distribution<float> dist(-1.0f, 1.0f);
        float before_sq = 0.0f;
        for (float& v : x) {
            v = dist(rng);
            before_sq += v * v;
        }
        rotate_head(x.data(), cfg, 23, table);
        float after_sq = 0.0f;
        for (float v : x) after_sq += v * v;
        CHECK_NEAR(std::sqrt((double)after_sq) / std::sqrt((double)before_sq), 1.0, 1e-5);
    }
}

// REQ: relative-displacement inner-product invariance.
void test_relative_displacement_invariance() {
    const int H = 20;
    const int R = 12;  // partial rotary: 8 tail dims pass through
    const Layout layouts[] = {Layout::NeoX, Layout::GptJ};
    const Mode modes[] = {Mode::Standard, Mode::NtkAware, Mode::YaRN};

    for (Layout layout : layouts) {
        for (Mode mode : modes) {
            Config cfg;
            cfg.head_dim = H;
            cfg.rotary_dim = R;
            cfg.layout = layout;
            cfg.mode = mode;
            cfg.scale = 6.0;
            cfg.original_window = 2048.0;
            cfg.alpha = 1.0;
            cfg.beta = 32.0;
            cfg.dynamic_length = (mode == Mode::NtkAware ? 8192 : 0);

            const FrequencyInfo info = compute_frequencies(cfg);
            const Table<double> table = build_table<double>(cfg, 256, false);

            const std::vector<double> q = random_vector(H, 1001);
            const std::vector<double> k = random_vector(H, 2002);

            for (int delta : {0, 1, 3, 7, 19}) {
                const int p1 = 2;
                const int p2 = p1 + delta;
                const int q1 = 53;
                const int k2 = q1 + delta;

                std::vector<double> a = q;
                std::vector<double> b = k;
                std::vector<double> c = q;
                std::vector<double> d = k;

                rotate_head(a.data(), cfg, p1, table);
                rotate_head(b.data(), cfg, p2, table);
                rotate_head(c.data(), cfg, q1, table);
                rotate_head(d.data(), cfg, k2, table);

                const double inner_first = dot(a, b);
                const double inner_second = dot(c, d);
                CHECK_NEAR(inner_first, inner_second, 1e-9);

                // Independent reference: relative rotation by delta*f_i.
                std::vector<double> q_ref = q;
                std::vector<double> k_ref = k;
                std::vector<double> rel_angles(info.pairs);
                for (int i = 0; i < info.pairs; ++i) {
                    rel_angles[i] = delta * info.inv_freq[i];
                }
                reference_rotate(k_ref, R, layout, rel_angles);
                const double expected = dot(q_ref, k_ref);
                CHECK_NEAR(inner_first, expected, 1e-9);

                // delta == 0 must reduce to the plain q.k dot product.
                if (delta == 0) {
                    CHECK_NEAR(inner_first, dot(q, k), 1e-9);
                }
            }
        }
    }

    // With the YaRN temperature table the same invariance holds; the constant
    // mscale^2 gain multiplies every placement equally.
    {
        Config cfg;
        cfg.head_dim = 16;
        cfg.rotary_dim = 16;
        cfg.layout = Layout::NeoX;
        cfg.mode = Mode::YaRN;
        cfg.scale = 8.0;
        const Table<double> table = build_table<double>(cfg, 200, true);
        const std::vector<double> q = random_vector(16, 3003);
        const std::vector<double> k = random_vector(16, 4004);
        const int delta = 5;

        std::vector<double> a = q, b = k, c = q, d = k;
        rotate_head(a.data(), cfg, 10, table);
        rotate_head(b.data(), cfg, 10 + delta, table);
        rotate_head(c.data(), cfg, 80, table);
        rotate_head(d.data(), cfg, 80 + delta, table);
        CHECK_NEAR(dot(a, b), dot(c, d), 1e-8);

        const double m2 = table.mscale * table.mscale;
        std::vector<double> k_rel = k;
        const FrequencyInfo info = compute_frequencies(cfg);
        std::vector<double> angles(info.pairs);
        for (int i = 0; i < info.pairs; ++i) angles[i] = delta * info.inv_freq[i];
        reference_rotate(k_rel, 16, Layout::NeoX, angles);
        CHECK_NEAR(dot(a, b), m2 * dot(q, k_rel), 1e-8);
    }
}

// Variable-length packed batch with non-contiguous position ids.
void test_batched_noncontiguous_positions() {
    const int tokens = 8;
    const int heads = 2;
    const int H = 8;
    const int R = 6;
    const int positions[tokens] = {0, 1, 2, 3, 10, 11, 12, 7};

    for (Layout layout : {Layout::NeoX, Layout::GptJ}) {
        Config cfg;
        cfg.head_dim = H;
        cfg.rotary_dim = R;
        cfg.layout = layout;
        cfg.mode = Mode::Standard;
        const Table<double> table = build_table<double>(cfg, 13);

        std::vector<double> data(static_cast<std::size_t>(tokens) * heads * H);
        std::vector<double> original = data;
        for (std::size_t i = 0; i < data.size(); ++i) {
            data[i] = std::sin(0.7 * static_cast<double>(i) + 0.3);
            original[i] = data[i];
        }

        apply_rope_tokens(data.data(), tokens, heads, H, R, positions, table, layout);

        for (int t = 0; t < tokens; ++t) {
            for (int h = 0; h < heads; ++h) {
                std::vector<double> expected(H);
                for (int d = 0; d < H; ++d) {
                    expected[d] =
                        original[((static_cast<std::size_t>(t) * heads + h) * H + d)];
                }
                rotate_head_row(expected.data(), R, layout,
                                table.cos_row(positions[t]),
                                table.sin_row(positions[t]));
                for (int d = 0; d < H; ++d) {
                    const double actual =
                        data[((static_cast<std::size_t>(t) * heads + h) * H + d)];
                    CHECK_NEAR(actual, expected[d], 1e-12);
                }
            }
        }

        // Out-of-cache position is rejected.
        const int bad_positions[1] = {13};
        check_throws([&] {
            apply_rope_tokens(data.data(), 1, heads, H, R, bad_positions, table, layout);
        });
    }
}

// Incremental single-token decode rotated in place, aligned to KV-cache offset.
void test_decode_kv_cache_alignment() {
    const int prefill = 6;
    const int decode_steps = 4;
    const int heads = 2;
    const int H = 8;
    const int R = 8;
    const int total = prefill + decode_steps;

    Config cfg;
    cfg.head_dim = H;
    cfg.rotary_dim = R;
    cfg.layout = Layout::NeoX;
    cfg.mode = Mode::YaRN;
    cfg.scale = 4.0;
    cfg.original_window = 2048.0;
    const Table<double> table = build_table<double>(cfg, total + 2, true);

    // Linear KV cache: [slot][head][head_dim], one K vector per token.
    std::vector<double> cache(static_cast<std::size_t>(total) * heads * H, 0.0);
    std::vector<std::vector<double>> originals(total);
    std::uint64_t seed = 777;
    for (int t = 0; t < total; ++t) {
        originals[t] = random_vector(heads * H, seed + static_cast<std::uint64_t>(t) * 17);
        for (int h = 0; h < heads; ++h) {
            for (int d = 0; d < H; ++d) {
                cache[((static_cast<std::size_t>(t) * heads + h) * H + d)] =
                    originals[t][static_cast<std::size_t>(h) * H + d];
            }
        }
    }

    // Prefill: rotate each cached token at its absolute position == slot index.
    std::vector<int> prefill_pos(prefill);
    for (int t = 0; t < prefill; ++t) prefill_pos[t] = t;
    apply_rope_tokens(cache.data(), prefill, heads, H, R, prefill_pos.data(),
                      table, cfg.layout);

    for (int t = 0; t < prefill; ++t) {
        for (int h = 0; h < heads; ++h) {
            std::vector<double> expected(H);
            for (int d = 0; d < H; ++d) {
                expected[d] = originals[t][static_cast<std::size_t>(h) * H + d];
            }
            rotate_head(expected.data(), cfg, t, table);
            for (int d = 0; d < H; ++d) {
                const double actual =
                    cache[((static_cast<std::size_t>(t) * heads + h) * H + d)];
                CHECK_NEAR(actual, expected[d], 1e-11);
            }
        }
    }

    // Decode: cache offset advances one slot per token; rotate the new token
    // in place at absolute position (prefill + step), then store into slot.
    for (int step = 0; step < decode_steps; ++step) {
        const int slot = prefill + step;
        const int cache_offset = prefill + step;  // number of filled slots
        const int absolute_position = cache_offset;
        CHECK_TRUE(absolute_position == slot);

        double* new_token =
            cache.data() + static_cast<std::size_t>(slot) * heads * H;
        for (int h = 0; h < heads; ++h) {
            for (int d = 0; d < H; ++d) {
                new_token[static_cast<std::size_t>(h) * H + d] =
                    originals[slot][static_cast<std::size_t>(h) * H + d];
            }
        }
        apply_rope_decode(new_token, heads, H, R, absolute_position, table, cfg.layout);

        for (int h = 0; h < heads; ++h) {
            std::vector<double> expected(H);
            for (int d = 0; d < H; ++d) {
                expected[d] = originals[slot][static_cast<std::size_t>(h) * H + d];
            }
            rotate_head(expected.data(), cfg, absolute_position, table);
            for (int d = 0; d < H; ++d) {
                CHECK_NEAR(new_token[static_cast<std::size_t>(h) * H + d],
                           expected[d], 1e-11);
            }
        }
    }

    // End-to-end alignment invariant across prefill and decode slots:
    // cached K at slot a and slot b obey relative-displacement invariance.
    for (int a = 0; a < prefill; ++a) {
        const int b = prefill + 1;  // first decode slot, position prefill+1
        const int delta = b - a;
        for (int h = 0; h < heads; ++h) {
            const double* ka = cache.data() + ((static_cast<std::size_t>(a) * heads + h) * H);
            const double* kb = cache.data() + ((static_cast<std::size_t>(b) * heads + h) * H);
            double inner = 0.0;
            for (int d = 0; d < H; ++d) inner += ka[d] * kb[d];

            // Reference: rotate original vectors at their absolute positions.
            std::vector<double> ra(H), rb(H);
            for (int d = 0; d < H; ++d) {
                ra[d] = originals[a][static_cast<std::size_t>(h) * H + d];
                rb[d] = originals[b][static_cast<std::size_t>(h) * H + d];
            }
            rotate_head(ra.data(), cfg, a, table);
            rotate_head(rb.data(), cfg, b, table);
            double ref_inner = 0.0;
            for (int d = 0; d < H; ++d) ref_inner += ra[d] * rb[d];
            CHECK_NEAR(inner, ref_inner, 1e-9);

            // And the result depends only on the relative offset delta.
            std::vector<double> rel = originals[b];
            std::vector<double> rel_head(H);
            for (int d = 0; d < H; ++d) rel_head[d] = rel[static_cast<std::size_t>(h) * H + d];
            const FrequencyInfo info = compute_frequencies(cfg);
            std::vector<double> angles(info.pairs);
            for (int i = 0; i < info.pairs; ++i) angles[i] = delta * info.inv_freq[i];
            reference_rotate(rel_head, R, cfg.layout, angles);
            double expected_rel = 0.0;
            for (int d = 0; d < H; ++d) {
                expected_rel += originals[a][static_cast<std::size_t>(h) * H + d] *
                                rel_head[d];
            }
            const double m2 = table.mscale * table.mscale;
            CHECK_NEAR(inner, m2 * expected_rel, 1e-8);
        }
    }
}

// NTK-aware dynamic base scaling behavior.
void test_ntk_aware_scaling() {
    Config cfg;
    cfg.head_dim = 128;
    cfg.rotary_dim = 128;
    cfg.theta = 10000.0;
    cfg.mode = Mode::NtkAware;
    cfg.scale = 2.0;
    cfg.original_window = 2048.0;

    const FrequencyInfo static_info = compute_frequencies(cfg);
    CHECK_NEAR(static_info.effective_theta,
               10000.0 * std::pow(2.0, 128.0 / 126.0), 1e-9);
    CHECK_NEAR(static_info.inv_freq[0], 1.0, 1e-15);
    CHECK_NEAR(static_info.inv_freq[63] / std::pow(10000.0, -126.0 / 128.0),
               0.5, 1e-10);
    CHECK_NEAR(static_info.mscale, 1.0, 1e-15);

    // Dynamic length tracking the live context ratio.
    cfg.dynamic_length = 4096;
    const FrequencyInfo dyn = compute_frequencies(cfg);
    CHECK_NEAR(dyn.effective_theta,
               10000.0 * std::pow(2.0, 128.0 / 126.0), 1e-9);
    CHECK_NEAR(dyn.inv_freq[63] / std::pow(10000.0, -126.0 / 128.0), 0.5, 1e-10);

    // Dynamic length at/below L_orig stays at the original base (degenerate).
    cfg.dynamic_length = 2048;
    const FrequencyInfo at_window = compute_frequencies(cfg);
    Config standard;
    standard.head_dim = 128;
    standard.rotary_dim = 128;
    standard.theta = 10000.0;
    standard.mode = Mode::Standard;
    const FrequencyInfo std_info = compute_frequencies(standard);
    CHECK_TRUE(close_vec(at_window.inv_freq, std_info.inv_freq, 1e-12));

    // R = 2 has only the i=0 frequency (always 1): no NaN, correct result.
    Config tiny;
    tiny.head_dim = 4;
    tiny.rotary_dim = 2;
    tiny.mode = Mode::NtkAware;
    tiny.scale = 8.0;
    tiny.dynamic_length = 99999;
    const FrequencyInfo tiny_info = compute_frequencies(tiny);
    CHECK_TRUE(std::isfinite(tiny_info.effective_theta));
    CHECK_NEAR(tiny_info.inv_freq[0], 1.0, 1e-15);
}

// Both layouts produce identical results through the batched and decode APIs
// when fed the same logical pairs (cross-API consistency).
void test_api_consistency() {
    const int H = 10;
    const int R = 8;
    Config cfg;
    cfg.head_dim = H;
    cfg.rotary_dim = R;
    cfg.mode = Mode::YaRN;
    cfg.scale = 3.0;
    const Table<double> table = build_table<double>(cfg, 16);

    for (Layout layout : {Layout::NeoX, Layout::GptJ}) {
        cfg.layout = layout;
        std::vector<double> head = random_vector(H, 55);
        std::vector<double> via_head = head;
        std::vector<double> via_decode = head;
        std::vector<double> via_row = head;

        rotate_head(via_head.data(), cfg, 9, table);
        apply_rope_decode(via_decode.data(), 1, H, R, 9, table, layout);
        rotate_head_row(via_row.data(), R, layout, table.cos_row(9), table.sin_row(9));

        CHECK_TRUE(close_vec(via_head, via_decode, 1e-13));
        CHECK_TRUE(close_vec(via_head, via_row, 1e-13));

        // On-the-fly row builder matches the cached table row.
        std::vector<double> c(R / 2), s(R / 2);
        build_position_row<double>(cfg, 9, c.data(), s.data());
        CHECK_TRUE(close_vec(c, std::vector<double>(table.cos_row(9),
                                                    table.cos_row(9) + R / 2), 1e-13));
        CHECK_TRUE(close_vec(s, std::vector<double>(table.sin_row(9),
                                                    table.sin_row(9) + R / 2), 1e-13));
    }
}

}  // namespace

int main() {
    const TestEntry cases[] = {
        {"REQ-0", "config validation and error handling", test_config_validation},
        {"CORE", "standard frequency/table reference math", test_standard_frequency_and_table},
        {"REQ-1", "s=1 degeneration equivalence (all modes/layouts)", test_s1_degeneration},
        {"YARN", "YaRN ratio/ramp/blend/mscale formula fidelity", test_yarn_formula_fidelity},
        {"REQ-4", "gamma ramp and blend boundary continuity", test_boundary_continuity},
        {"CORE", "analytic pair rotation and inverse", test_pair_rotation_analytic},
        {"REQ-2", "orthogonality and norm preservation (layouts/partial/modes)",
         test_orthogonality_and_norm},
        {"REQ-3", "relative displacement inner-product invariance",
         test_relative_displacement_invariance},
        {"BATCH", "variable-length packed batch with non-contiguous position_ids",
         test_batched_noncontiguous_positions},
        {"DECODE", "single-token in-place decode aligned to KV-cache offset",
         test_decode_kv_cache_alignment},
        {"NTK", "NTK-aware dynamic base-frequency scaling", test_ntk_aware_scaling},
        {"API", "head / decode / row API consistency", test_api_consistency},
    };

    std::printf("rope:: kernel test suite (C++17, stdlib only)\n");
    for (const TestEntry& entry : cases) {
        run_case(entry);
    }

    std::printf("\n========================================\n");
    std::printf("Total assertions: %d, failures: %d\n", g_checks, g_failures);
    if (g_failures == 0) {
        std::printf("ALL TESTS PASSED\n");
        return 0;
    }
    std::printf("TESTS FAILED\n");
    return 1;
}
