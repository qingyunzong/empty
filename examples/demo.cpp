// End-to-end demo of the adcore kernel: operators + pruning, Tape-of-Tape
// HVP, and Revolve checkpointed long-chain gradients.
#include "adcore/revolve.hpp"

#include <cmath>
#include <cstdio>
#include <vector>

using namespace adcore;

struct DemoStep {
    template <class B>
    std::vector<typename B::S> operator()(const B& bk, int,
                                           const std::vector<typename B::S>& s) const {
        using S = typename B::S;
        S x = s[0], z = s[1];
        S nx = bk.tanh(bk.add(bk.mul(bk.constant(0.35), x),
                               bk.mul(bk.constant(0.25), bk.sin(z))));
        S nz = bk.tanh(bk.add(bk.mul(bk.constant(0.30), z),
                               bk.mul(bk.constant(0.20), bk.sin(x))));
        return {nx, nz};
    }
};

struct DemoTerminal {
    template <class B>
    typename B::S operator()(const B& bk, const std::vector<typename B::S>& s) const {
        return bk.add(bk.mul(bk.constant(0.5),
                             bk.add(bk.mul(s[0], s[0]), bk.mul(s[1], s[1]))),
                      bk.mul(bk.constant(0.3), bk.sin(bk.add(s[0], s[1]))));
    }
};

int main() {
    std::printf("adcore demo — C++17 stdlib-only reverse AD + Revolve\n\n");

    // 1) Basic tape + pruning with a dead branch.
    {
        Tape tape;
        Var x = tape.input(0.8);
        Var z = tape.input(-1.1);
        Var y = tape.add(tape.add(tape.mul(x, x), tape.sin(x)), tape.mul(z, z));
        Var dead = tape.add(5.0 * x, tape.cos(x));
        std::vector<Var> X = {x};
        auto report = tape.prune(y, X);
        tape.reverse(y, &report.keep);
        (void)dead;
        std::printf("[prune] nodes=%d kept=%d  dy/dx=%.10f (analytic %.10f)  "
                    "pruned dy/dz=%.0f (full would be %.2f)  dead adj=%.0f\n\n",
                    report.total, report.kept, tape.grad(x), 2.0 * 0.8 + std::cos(0.8),
                    tape.grad(z), 2.0 * -1.1, tape.grad(dead));
    }

    // 2) Tape-of-Tape HVP for f = x^2 + sin(x) (H = 2 - sin(x)).
    {
        Tape tape;
        Var x = tape.input(0.7);
        Var y = tape.add(tape.mul(x, x), tape.sin(x));
        std::vector<double> v = {1.0};
        std::vector<double> hv = tape.hvp(y, {x}, v);
        double analytic = 2.0 - std::sin(0.7);
        std::printf("[hvp] f=x^2+sin(x) at x=0.7, v=1: Hv=%.12f analytic=%.12f err=%.2e\n\n",
                    hv[0], analytic, std::abs(hv[0] - analytic));
    }

    // 3) Revolve binomial checkpointed chain vs full Tape.
    {
        const int L = 10, S = 3;
        std::vector<double> x0 = {0.60, -0.40};
        DemoStep step;
        DemoTerminal terminal;
        RevolvePlan plan = RevolveScheduler(L, S).buildBinomial();
        auto res = runCheckpointedChain(plan, x0, step, terminal);
        std::vector<double> ref = fullTapeChainGradient(L, x0, step, terminal);
        double err = std::max(std::abs(res.gradInitial[0] - ref[0]),
                              std::abs(res.gradInitial[1] - ref[1]));
        std::printf("[revolve] L=%d S=%d level=%d peakSlots=%d (cap %d)\n",
                    L, S, plan.binomialLevel, res.peakSlots, S);
        std::printf("          binomial UTurn strides:");
        for (const RevAction& a : plan.actions)
            if (a.type == RevActionType::UTurn) std::printf(" %d", a.end - a.start);
        std::printf("\n");
        std::printf("          recompute=%lld (DP optimum %lld, Revolve bound %lld)\n",
                    res.recomputeSteps, plan.optimalRecompute, plan.overheadBound);
        std::printf("          y=%.10f\n", res.y);
        std::printf("          grad cp = (%.12f, %.12f)\n", res.gradInitial[0], res.gradInitial[1]);
        std::printf("          grad tape=(%.12f, %.12f)  max|diff|=%.2e\n",
                    ref[0], ref[1], err);
    }
    return 0;
}
