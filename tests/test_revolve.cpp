#include "adcore/revolve.hpp"
#include "fd.hpp"
#include "test_util.hpp"

#include <cmath>
#include <cstdio>
#include <vector>

using namespace adcore;

// Nonlinear coupled long-chain step (state dimension D=2).  The same generic
// definition drives plain double sweeps, segment Tape UTurns and the full
// reference Tape.  tanh keeps the trajectory bounded over long L.
struct ChainStep {
    template <class B>
    std::vector<typename B::S> operator()(const B& bk, int /*step*/,
                                           const std::vector<typename B::S>& s) const {
        using S = typename B::S;
        S x = s[0];
        S z = s[1];

        S drive = bk.add(bk.mul(bk.constant(0.35), x),
                         bk.mul(bk.constant(0.25), bk.sin(z)));
        S nx = bk.tanh(bk.add(drive,
                              bk.mul(bk.constant(0.10),
                                     bk.cos(bk.mul(bk.constant(0.70), z)))));
        S nz = bk.tanh(bk.add(
            bk.add(bk.mul(bk.constant(0.30), z), bk.mul(bk.constant(0.20), bk.sin(x))),
            bk.mul(bk.constant(0.05), bk.mul(x, z))));
        // A smooth-ish nonlinear coupling through tanh of a linear mix.
        S mix = bk.tanh(bk.add(bk.mul(bk.constant(0.2), x),
                               bk.mul(bk.constant(0.15), z)));
        nx = bk.add(nx, bk.mul(bk.constant(0.02), mix));
        return {nx, nz};
    }
};

struct ChainTerminal {
    template <class B>
    typename B::S operator()(const B& bk, const std::vector<typename B::S>& s) const {
        using S = typename B::S;
        S x = s[0];
        S z = s[1];
        S q = bk.add(x, z);
        S quad = bk.mul(bk.constant(0.5), bk.add(bk.mul(x, x), bk.mul(z, z)));
        S sine = bk.mul(bk.constant(0.30), bk.sin(q));
        S th = bk.mul(bk.constant(0.10), bk.tanh(bk.mul(bk.constant(0.5), q)));
        return bk.add(bk.add(quad, sine), th);
    }
};

// Variant chain that additionally routes a piecewise-linear activation through
// every step (exercises PWL local slopes inside checkpointed segment tapes).
struct PwlChainStep {
    PwlCurve clip = PwlCurve({-1.0, -0.5, 0.5, 1.0}, {-1.0, -1.0, 1.0, 1.0});

    template <class B>
    std::vector<typename B::S> operator()(const B& bk, int /*step*/,
                                         const std::vector<typename B::S>& s) const {
        using S = typename B::S;
        S x = s[0];
        S z = s[1];
        S nx = bk.tanh(bk.add(bk.mul(bk.constant(0.4), x),
                               bk.mul(bk.constant(0.3), bk.sin(z))));
        S nz = bk.tanh(bk.add(bk.mul(bk.constant(0.4), z),
                               bk.mul(bk.constant(0.2), bk.cos(x))));
        S p = bk.pwl(bk.add(x, bk.mul(bk.constant(0.1), z)), clip);
        nx = bk.add(nx, bk.mul(bk.constant(0.05), p));
        return {nx, nz};
    }
};

static double chainDoubleY(int L, const std::vector<double>& x0) {
    ChainStep step;
    ChainTerminal terminal;
    DoubleBackend bk;
    std::vector<double> s = x0;
    for (int i = 0; i < L; ++i) s = step(bk, i, s);
    return terminal(bk, s);
}

// Independent memoized DP optimum of the binomial segment recurrence.
static long long independentDp(int n, int q) {
    static std::vector<std::vector<long long>> memo;
    if (n <= 1 || q <= 0) return n;
    if ((int)memo.size() <= n) memo.resize(n + 1);
    if ((int)memo[n].size() <= q) memo[n].assign(q + 1, -1);
    if (memo[n][q] >= 0) return memo[n][q];
    long long best = std::numeric_limits<long long>::max();
    for (int k = 1; k < n; ++k)
        best = std::min(best, (long long)k + independentDp(n - k, q - 1) + independentDp(k, q));
    return memo[n][q] = best;
}

static void testBinomialFormulas() {
    std::printf("-- binomial coefficient / Revolve bound formulas\n");
    AD_CHECK(binomialCapacity(2, 2) == 6);    // C(4,2)
    AD_CHECK(binomialCapacity(4, 3) == 35);   // C(7,4)
    AD_CHECK(binomialCapacity(1, 5) == 6);   // C(6,1)
    AD_CHECK(revolveOverheadBound(6, 2) == 8);
    AD_CHECK(revolveOverheadBound(20, 4) == 39);
    AD_CHECK(revolveOverheadBound(100, 5) == 316);
    AD_CHECK(revolveOverheadBound(1, 1) == 0);
}

static void testScheduleGridAndGradients() {
    std::printf("-- Revolve grid: slots, recompute bound, gradient equivalence\n");
    const std::vector<double> x0 = {0.60, -0.40};
    ChainStep step;
    ChainTerminal terminal;

    const int Ls[] = {2, 3, 5, 6, 8, 10, 15, 20, 30, 50};
    const int Ss[] = {1, 2, 3, 4};
    double worstGradErr = 0.0;
    for (int L : Ls) {
        for (int S : Ss) {
            if (S >= L) continue;  // task regime: 1 <= S < L
            RevolveScheduler scheduler(L, S);
            RevolvePlan plan = scheduler.build();

            ChainResult<ChainStep, ChainTerminal> res =
                runCheckpointedChain(plan, x0, step, terminal);
            std::vector<double> ref = fullTapeChainGradient(L, x0, step, terminal);

            double err = 0.0;
            for (int j = 0; j < 2; ++j) err = std::max(err, std::abs(res.gradInitial[j] - ref[j]));
            worstGradErr = std::max(worstGradErr, err);

            // Hard memory invariant: at most S complete state copies resident.
            AD_CHECK_LE(res.peakSlots, S);
            AD_CHECK_LE(plan.peakSlots, S);
            AD_CHECK_GE(res.peakSlots, 1);
            // In the S < L regime the binomial chain binds all S slots.
            AD_CHECK(res.peakSlots == S);

            // Recompute count equals the independent theoretical DP optimum.
            long long dp = independentDp(L, S - 1);
            AD_CHECK(res.recomputeSteps == dp);
            AD_CHECK(plan.optimalRecompute == dp);
            AD_CHECK(res.recomputeSteps == plan.uturnSteps + plan.rebuildForwardSteps);
            AD_CHECK(plan.uturnSteps == L);  // UTurn intervals partition the chain

            // Nested binomial rebuild overhead stays within the canonical
            // Griewank-Walther Revolve overhead bound.
            AD_CHECK_LE(res.rebuildForwardSteps, plan.overheadBound);
            AD_CHECK_LE(res.recomputeSteps, (long long)L + plan.overheadBound);

            // Gradients agree with the full Tape reverse (numerically identical).
            AD_CHECK_LE(err, 1e-9);

            std::printf("  L=%3d S=%d level=%d peak=%d recompute=%4lld (dp=%4lld) "
                        "rebuild=%3lld bound=%4lld gradErr=%.2e actions=%3zu\n",
                        L, S, plan.binomialLevel, res.peakSlots, res.recomputeSteps, dp,
                        res.rebuildForwardSteps, plan.overheadBound, err, plan.actions.size());
        }
    }
    std::printf("  worst checkpointed-vs-full gradient error = %.3e\n", worstGradErr);
    AD_CHECK_LE(worstGradErr, 1e-9);
}

static void testCheckpointedVsCentralFD() {
    std::printf("-- checkpointed chain gradient vs central finite differences\n");
    const std::vector<double> x0 = {0.55, -0.35};
    ChainStep step;
    ChainTerminal terminal;
    for (auto [L, S] : std::vector<std::pair<int, int>>{{5, 2}, {8, 3}, {12, 2}}) {
        RevolvePlan plan = RevolveScheduler(L, S).build();
        auto res = runCheckpointedChain(plan, x0, step, terminal);
        std::vector<double> gFd =
            adtest::centralGradient([&](const std::vector<double>& x) { return chainDoubleY(L, x); },
                                    x0, 1e-6);
        for (int j = 0; j < 2; ++j) {
            double err = std::abs(res.gradInitial[j] - gFd[j]);
            std::printf("  L=%d S=%d d x[%d]: cp=% .10g fd=% .10g err=%.3e\n", L, S, j,
                        res.gradInitial[j], gFd[j], err);
            AD_CHECK_NEAR(res.gradInitial[j], gFd[j], 1e-6);
        }
        // Scalar value matches the plain double chain.
        AD_CHECK_NEAR(res.y, chainDoubleY(L, x0), 1e-12);
    }
}

static void testSingleSlot() {
    std::printf("-- S=1 degenerates to one full-segment UTurn\n");
    const std::vector<double> x0 = {0.4, -0.2};
    ChainStep step;
    ChainTerminal terminal;
    int L = 20;
    RevolvePlan plan = RevolveScheduler(L, 1).build();
    AD_CHECK(plan.peakSlots == 1);
    AD_CHECK(plan.rebuildForwardSteps == 0);
    AD_CHECK(plan.uturnSteps == L);
    // Exactly one UTurn action covering [0,L).
    int uturns = 0;
    for (const auto& a : plan.actions)
        if (a.type == RevActionType::UTurn) {
            ++uturns;
            AD_CHECK(a.start == 0 && a.end == L);
        }
    AD_CHECK(uturns == 1);
    auto res = runCheckpointedChain(plan, x0, step, terminal);
    std::vector<double> ref = fullTapeChainGradient(L, x0, step, terminal);
    AD_CHECK(res.peakSlots == 1);
    AD_CHECK_NEAR(res.gradInitial[0], ref[0], 1e-12);
    AD_CHECK_NEAR(res.gradInitial[1], ref[1], 1e-12);
}

static void testPwlChainAndLongStress() {
    std::printf("-- PWL chain equivalence and long-L stress (slot cap)\n");
    const std::vector<double> x0 = {0.5, -0.4};
    PwlChainStep step;
    ChainTerminal terminal;

    for (auto [L, S] : std::vector<std::pair<int, int>>{{20, 3}, {40, 4}}) {
        RevolvePlan plan = RevolveScheduler(L, S).build();
        auto res = runCheckpointedChain(plan, x0, step, terminal);
        std::vector<double> ref = fullTapeChainGradient(L, x0, step, terminal);
        double err = std::max(std::abs(res.gradInitial[0] - ref[0]),
                              std::abs(res.gradInitial[1] - ref[1]));
        std::printf("  PWL L=%d S=%d peak=%d recompute=%lld gradErr=%.3e\n", L, S,
                    res.peakSlots, res.recomputeSteps, err);
        AD_CHECK_LE(res.peakSlots, S);
        AD_CHECK_LE(err, 1e-10);
    }

    // Long stress with a tight slot cap; verify cap and equivalence.
    const int L = 160, S = 3;
    RevolvePlan plan = RevolveScheduler(L, S).build();
    auto res = runCheckpointedChain(plan, x0, ChainStep{}, ChainTerminal{});
    std::vector<double> ref = fullTapeChainGradient(L, x0, ChainStep{}, ChainTerminal{});
    double err = std::max(std::abs(res.gradInitial[0] - ref[0]),
                          std::abs(res.gradInitial[1] - ref[1]));
    std::printf("  stress L=%d S=%d peak=%d recompute=%lld dp=%lld gradErr=%.3e\n", L, S,
                res.peakSlots, res.recomputeSteps, plan.optimalRecompute, err);
    AD_CHECK(res.peakSlots == S);
    AD_CHECK_LE(res.recomputeSteps, (long long)L + plan.overheadBound);
    AD_CHECK_LE(err, 1e-7);
}

static void testPlanTraceValidity() {
    std::printf("-- independent action-trace simulation across grid\n");
    for (int S = 1; S <= 6; ++S) {
        for (int L = S + 1; L <= 40; ++L) {
            RevolvePlan plan = RevolveScheduler(L, S).build();
            std::vector<int> cpPos(S, -1);
            std::vector<char> occ(S, 0);
            int peak = 0, pos = 0, frontier = L;
            for (const RevAction& a : plan.actions) {
                switch (a.type) {
                    case RevActionType::Store:
                        AD_CHECK(pos == a.pos);
                        cpPos[a.slot] = a.pos;
                        occ[a.slot] = 1;
                        peak = std::max(peak, (int)std::count(occ.begin(), occ.end(), 1));
                        break;
                    case RevActionType::Release:
                        occ[a.slot] = 0;
                        break;
                    case RevActionType::Restore:
                        AD_CHECK(occ[a.slot]);
                        pos = cpPos[a.slot];
                        break;
                    case RevActionType::Forward:
                        AD_CHECK(pos == a.start);
                        pos = a.end;
                        break;
                    case RevActionType::UTurn:
                        AD_CHECK(pos == a.start);
                        AD_CHECK(frontier == a.end);
                        frontier = a.start;
                        break;
                }
            }
            AD_CHECK_LE(peak, S);
            AD_CHECK(frontier == 0);
        }
    }
}

static void testCanonicalBinomialStride() {
    std::printf("-- canonical Pascal binomial-stride Revolve plan\n");

    // Dense action-trace simulation + theoretical bound validation.
    for (int S = 1; S <= 6; ++S) {
        for (int L = S + 1; L <= 80; ++L) {
            RevolvePlan plan = RevolveScheduler(L, S).buildBinomial();
            std::vector<int> cpPos(S, -1);
            std::vector<char> occ(S, 0);
            int peak = 0, pos = 0, frontier = L;
            for (const RevAction& a : plan.actions) {
                switch (a.type) {
                    case RevActionType::Store:
                        AD_CHECK(pos == a.pos);
                        cpPos[a.slot] = a.pos;
                        occ[a.slot] = 1;
                        peak = std::max(peak, (int)std::count(occ.begin(), occ.end(), 1));
                        break;
                    case RevActionType::Release:
                        occ[a.slot] = 0;
                        break;
                    case RevActionType::Restore:
                        AD_CHECK(occ[a.slot]);
                        pos = cpPos[a.slot];
                        break;
                    case RevActionType::Forward:
                        AD_CHECK(pos == a.start);
                        pos = a.end;
                        break;
                    case RevActionType::UTurn:
                        AD_CHECK(pos == a.start);
                        AD_CHECK(frontier == a.end);
                        frontier = a.start;
                        break;
                }
            }
            AD_CHECK_LE(peak, S);
            AD_CHECK(frontier == 0);
            AD_CHECK_LE(plan.peakSlots, S);
            AD_CHECK_LE(plan.rebuildForwardSteps, plan.overheadBound);
            AD_CHECK_LE(plan.uturnSteps + plan.rebuildForwardSteps,
                        (long long)L + plan.overheadBound);
        }
    }

    // End-to-end chain equivalence on the binomial-stride schedule.
    const std::vector<double> x0 = {0.60, -0.40};
    ChainStep step;
    ChainTerminal terminal;
    const std::pair<int, int> cases[] = {{6, 2}, {10, 3}, {20, 4}, {30, 2},
                                         {40, 4}, {50, 3}, {12, 1}};
    double worstErr = 0.0;
    for (auto [L, S] : cases) {
        RevolvePlan plan = RevolveScheduler(L, S).buildBinomial();
        ChainResult<ChainStep, ChainTerminal> res =
            runCheckpointedChain(plan, x0, step, terminal);
        std::vector<double> ref = fullTapeChainGradient(L, x0, step, terminal);
        double err = std::max(std::abs(res.gradInitial[0] - ref[0]),
                              std::abs(res.gradInitial[1] - ref[1]));
        worstErr = std::max(worstErr, err);
        AD_CHECK_LE(res.peakSlots, S);
        AD_CHECK_LE(err, 1e-9);
        AD_CHECK(res.recomputeSteps == plan.uturnSteps + plan.rebuildForwardSteps);
        AD_CHECK(res.uturnSteps == plan.uturnSteps);
        AD_CHECK(res.rebuildForwardSteps == plan.rebuildForwardSteps);

        int utCount = 0, maxSeg = 0;
        std::vector<int> strides;
        for (const RevAction& a : plan.actions)
            if (a.type == RevActionType::UTurn) {
                ++utCount;
                int len = a.end - a.start;
                maxSeg = std::max(maxSeg, len);
                strides.push_back(len);
            }
        std::printf("  binom L=%2d S=%d level=%d peak=%d UTurns=%2d strides=[", L, S,
                    plan.binomialLevel, res.peakSlots, utCount);
        for (std::size_t k = 0; k < strides.size(); ++k)
            std::printf("%s%d", k ? "," : "", strides[k]);
        std::printf("] recompute=%lld bound=%lld err=%.1e\n", res.recomputeSteps,
                    plan.overheadBound, err);
        if (S >= 2 && L >= 10) {
            AD_CHECK(utCount >= 2);
            AD_CHECK(maxSeg < L);  // binomial nesting bounds every sector
        }
    }
    AD_CHECK_LE(worstErr, 1e-9);

    // PWL chain through the binomial schedule.
    RevolvePlan pwlPlan = RevolveScheduler(24, 3).buildBinomial();
    auto pwlRes = runCheckpointedChain(pwlPlan, x0, PwlChainStep{}, ChainTerminal{});
    std::vector<double> pwlRef =
        fullTapeChainGradient(24, x0, PwlChainStep{}, ChainTerminal{});
    double pwlErr = std::max(std::abs(pwlRes.gradInitial[0] - pwlRef[0]),
                             std::abs(pwlRes.gradInitial[1] - pwlRef[1]));
    AD_CHECK_LE(pwlRes.peakSlots, 3);
    AD_CHECK_LE(pwlErr, 1e-10);
}

static void runTests() {
    testBinomialFormulas();
    testScheduleGridAndGradients();
    testCheckpointedVsCentralFD();
    testSingleSlot();
    testPwlChainAndLongStress();
    testPlanTraceValidity();
    testCanonicalBinomialStride();
}

AD_TEST_MAIN("test_revolve")
