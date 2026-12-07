#include "adcore/tape.hpp"
#include "fd.hpp"
#include "test_util.hpp"

#include <cmath>
#include <cstdio>
#include <vector>

using namespace adcore;

template <class B>
typename B::S hessFormula2(const B& bk, typename B::S x0, typename B::S x1);

// Smooth nonlinear coupled function with a hand-derivable Hessian:
//   f = 0.5*(x0^2 + 2 x1^2 + 3 x2^2)
//       + 0.7 x0 x1 - 0.4 x1 x2 + 0.3 x0 x2
//       + 1.2 sin(0.5 x0 + 0.3 x1 - 0.2 x2)
//       + 0.8 tanh(0.4 x0 + 0.2 x2)
template <class B>
typename B::S hessFormula(const B& bk, const std::vector<typename B::S>& x) {
    using S = typename B::S;
    S x0 = x[0], x1 = x[1], x2 = x[2];
    S q = bk.add(bk.add(bk.mul(bk.constant(0.5), x0), bk.mul(bk.constant(0.3), x1)),
                 bk.mul(bk.constant(-0.2), x2));
    S r = bk.add(bk.mul(bk.constant(0.4), x0), bk.mul(bk.constant(0.2), x2));
    S quad = bk.add(bk.add(bk.mul(bk.constant(0.5), bk.mul(x0, x0)),
                           bk.mul(bk.constant(1.0), bk.mul(x1, x1))),
                    bk.mul(bk.constant(1.5), bk.mul(x2, x2)));
    S cross = bk.add(bk.add(bk.mul(bk.constant(0.7), bk.mul(x0, x1)),
                            bk.mul(bk.constant(-0.4), bk.mul(x1, x2))),
                     bk.mul(bk.constant(0.3), bk.mul(x0, x2)));
    S sinTerm = bk.mul(bk.constant(1.2), bk.sin(q));
    S tanhTerm = bk.mul(bk.constant(0.8), bk.tanh(r));
    return bk.add(bk.add(quad, cross), bk.add(sinTerm, tanhTerm));
}

static double hessDouble(const std::vector<double>& x) {
    return hessFormula(DoubleBackend{}, x);
}

static std::vector<double> hessTapeGrad(const std::vector<double>& x) {
    Tape tape;
    TapeBackend bk(tape);
    std::vector<Var> xv;
    for (double v : x) xv.push_back(tape.input(v));
    Var y = hessFormula(bk, xv);
    tape.reverse(y);
    return tape.grads(xv);
}

static std::vector<std::vector<double>> analyticHessian(const std::vector<double>& x) {
    double x0 = x[0], x1 = x[1], x2 = x[2];
    double q = 0.5 * x0 + 0.3 * x1 - 0.2 * x2;
    double r = 0.4 * x0 + 0.2 * x2;
    double t = std::tanh(r);
    double ct = 1.0 - t * t;
    double sq = std::sin(q);

    std::vector<std::vector<double>> H(3, std::vector<double>(3, 0.0));
    // quadratic part
    H[0][0] += 1.0;
    H[1][1] += 2.0;
    H[2][2] += 3.0;
    // cross terms
    H[0][1] += 0.7; H[1][0] += 0.7;
    H[1][2] += -0.4; H[2][1] += -0.4;
    H[0][2] += 0.3; H[2][0] += 0.3;
    // 1.2 sin(q): -1.2 sin(q) q q^T, qgrad = (0.5,0.3,-0.2)
    double qg[3] = {0.5, 0.3, -0.2};
    for (int i = 0; i < 3; ++i)
        for (int j = 0; j < 3; ++j)
            H[i][j] += -1.2 * sq * qg[i] * qg[j];
    // 0.8 tanh(r): -2*0.8*tanh(r)*(1-tanh^2) r r^T, rgrad=(0.4,0,0.2)
    double rg[3] = {0.4, 0.0, 0.2};
    double tanhHessCoef = -2.0 * 0.8 * t * ct;
    for (int i = 0; i < 3; ++i)
        for (int j = 0; j < 3; ++j)
            H[i][j] += tanhHessCoef * rg[i] * rg[j];
    return H;
}

static std::vector<double> analyticHvp(const std::vector<std::vector<double>>& H,
                                       const std::vector<double>& v) {
    std::vector<double> hv(3, 0.0);
    for (int i = 0; i < 3; ++i)
        for (int j = 0; j < 3; ++j) hv[i] += H[i][j] * v[j];
    return hv;
}

static std::vector<double> tapeHvp(const std::vector<double>& x,
                                   const std::vector<double>& v) {
    Tape tape;
    TapeBackend bk(tape);
    std::vector<Var> xv;
    for (double val : x) xv.push_back(tape.input(val));
    Var y = hessFormula(bk, xv);
    return tape.hvp(y, xv, v);
}

static void testHvpAgainstAnalyticAndFD() {
    std::printf("-- HVP vs analytic Hessian-vector and central FD\n");
    std::vector<std::vector<double>> points = {
        {0.4, -0.3, 0.2}, {0.1, 0.2, 0.3}, {-0.5, 0.4, 0.1}, {0.9, -0.8, 0.6}};
    std::vector<std::vector<double>> dirs = {
        {1.0, 0.0, 0.0}, {0.0, 1.0, 0.0}, {0.0, 0.0, 1.0},
        {0.3, -0.7, 0.5}, {-0.6, 0.2, 0.8}};
    double worstAnalytic = 0.0, worstFd = 0.0;
    for (const auto& x : points) {
        auto H = analyticHessian(x);
        for (const auto& v : dirs) {
            std::vector<double> hvAd = tapeHvp(x, v);
            std::vector<double> hvAn = analyticHvp(H, v);
            std::vector<double> hvFd =
                adtest::centralHvp(hessTapeGrad, x, v, 1e-5);
            for (int j = 0; j < 3; ++j) {
                worstAnalytic = std::max(worstAnalytic, std::abs(hvAd[j] - hvAn[j]));
                worstFd = std::max(worstFd, std::abs(hvAd[j] - hvFd[j]));
                AD_CHECK_NEAR(hvAd[j], hvAn[j], 1e-7);
                AD_CHECK_NEAR(hvAd[j], hvFd[j], 1e-6);
            }
        }
    }
    std::printf("  worst |HVP_ad - H_analytic v| = %.3e\n", worstAnalytic);
    std::printf("  worst |HVP_ad - FD_HVP|        = %.3e\n", worstFd);
    AD_CHECK_LE(worstAnalytic, 1e-7);
    AD_CHECK_LE(worstFd, 1e-6);
}

static void testFullHessianMatrix() {
    std::printf("-- full Hessian matrix via basis HVPs vs FD Hessian\n");
    std::vector<double> x = {0.35, -0.25, 0.45};
    // Second-derivative central differences are roundoff sensitive at 1e-5;
    // h ~ 1e-3 balances truncation and floating-point cancellation.
    auto Hfd = adtest::centralHessian(hessDouble, x, 1e-3);
    auto Han = analyticHessian(x);
    double worst = 0.0;
    for (int j = 0; j < 3; ++j) {
        std::vector<double> e(3, 0.0);
        e[j] = 1.0;
        std::vector<double> col = tapeHvp(x, e);  // H e_j = column j
        for (int i = 0; i < 3; ++i) {
            worst = std::max(worst, std::abs(col[i] - Hfd[i][j]));
            AD_CHECK_NEAR(col[i], Hfd[i][j], 1e-6);
            AD_CHECK_NEAR(col[i], Han[i][j], 1e-7);
        }
    }
    // Symmetry of the AD Hessian (HVP with basis gives symmetric columns).
    std::vector<double> h01 = tapeHvp(x, {1, 0, 0});
    std::vector<double> h10 = tapeHvp(x, {0, 1, 0});
    AD_CHECK_NEAR(h01[1], h10[0], 1e-10);
    std::printf("  worst Hessian entry vs central FD = %.3e\n", worst);
    AD_CHECK_LE(worst, 1e-6);
}

static void testHvpWithPruning() {
    std::printf("-- Tape-of-Tape HVP respects bidirectional pruning\n");
    // f(x0,x1) = useful nonlinear coupling on x0 plus a dead branch and an
    // excluded input z that only feeds a dead-ish unrelated term into y? Keep
    // it simple: y = h(x0,x1) + z^2 with X={x0,x1}; z excluded.
    auto build = [](const std::vector<double>& xv, const std::vector<double>& v,
                    bool pruned) {
        Tape tape;
        TapeBackend bk(tape);
        Var x0 = tape.input(xv[0]);
        Var x1 = tape.input(xv[1]);
        Var z = tape.input(2.0);
        Var h = hessFormula2(bk, x0, x1);
        Var y = tape.add(h, tape.mul(z, z));
        std::vector<Var> X = {x0, x1};
        std::vector<char> mask;
        const std::vector<char>* keep = nullptr;
        if (pruned) { mask = tape.pruneMask(y, X); keep = &mask; }
        return tape.hvp(y, X, v, keep);
    };
    std::vector<double> x = {0.4, -0.3};
    std::vector<double> v = {0.6, -0.4};
    std::vector<double> full = build(x, v, false);
    std::vector<double> pruned = build(x, v, true);
    for (int j = 0; j < 2; ++j) AD_CHECK_NEAR(pruned[j], full[j], 1e-12);

    // FD HVP of h alone (z term is constant w.r.t. X).
    auto gradH = [&](const std::vector<double>& xp) {
        Tape tape;
        TapeBackend bk(tape);
        Var x0 = tape.input(xp[0]);
        Var x1 = tape.input(xp[1]);
        Var y = hessFormula2(bk, x0, x1);
        std::vector<Var> X = {x0, x1};
        tape.reverse(y);
        return tape.grads(X);
    };
    std::vector<double> hvFd = adtest::centralHvp(gradH, x, v, 1e-5);
    for (int j = 0; j < 2; ++j) AD_CHECK_NEAR(pruned[j], hvFd[j], 1e-6);
}

// Two-variable smooth coupling used by the pruning-HVP check.
template <class B>
typename B::S hessFormula2(const B& bk, typename B::S x0, typename B::S x1) {
    using S = typename B::S;
    S q = bk.add(bk.mul(bk.constant(0.6), x0), bk.mul(bk.constant(0.4), x1));
    S a = bk.mul(bk.constant(0.5), bk.mul(x0, x0));
    S b = bk.mul(bk.constant(1.2), bk.mul(x1, x1));
    S c = bk.mul(bk.constant(0.8), bk.mul(x0, x1));
    S s = bk.mul(bk.constant(1.1), bk.sin(q));
    S t = bk.mul(bk.constant(0.7), bk.tanh(bk.add(x0, bk.mul(bk.constant(0.5), x1))));
    return bk.add(bk.add(bk.add(a, b), c), bk.add(s, t));
}

static void runTests() {
    testHvpAgainstAnalyticAndFD();
    testFullHessianMatrix();
    testHvpWithPruning();
}

AD_TEST_MAIN("test_hvp")
