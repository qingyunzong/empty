#include "adcore/tape.hpp"
#include "fd.hpp"
#include "test_util.hpp"

#include <cmath>
#include <cstdio>
#include <vector>

using namespace adcore;

// A nonlinear coupled formula exercising every recorded operator through the
// generic backend (so the same definition drives double FD and Tape AD).
template <class B>
typename B::S complexFormula(const B& bk, const std::vector<typename B::S>& x) {
    using S = typename B::S;
    S a = x[0];
    S b = x[1];
    S c = x[2];

    S trig = bk.add(bk.mul(bk.sin(a), bk.cos(b)), bk.tanh(bk.mul(bk.constant(1.3), c)));
    S ratio = bk.div(bk.exp(bk.mul(bk.constant(0.35), a)),
                     bk.add(bk.constant(1.0), bk.mul(bk.constant(0.12), b)));
    S power = bk.pow(bk.add(bk.constant(2.0), bk.mul(bk.constant(0.10), b)),
                     bk.constant(1.5));
    S logged = bk.log(bk.add(bk.constant(1.0), bk.mul(bk.constant(0.25), a)));
    S tangent = bk.tan(bk.mul(bk.constant(0.15), c));
    PwlCurve clip = PwlCurve::hardTanh(-0.5, 0.5);
    S pl = bk.pwl(bk.sub(a, bk.constant(0.6)), clip);
    S rel = bk.pwl(bk.sub(c, bk.constant(0.1)), PwlCurve::relu());
    S mixed = bk.add(bk.sub(bk.mul(trig, ratio), bk.mul(power, logged)),
                     bk.add(tangent, bk.add(pl, rel)));
    return bk.neg(mixed);
}

static double complexDouble(const std::vector<double>& x) {
    return complexFormula(DoubleBackend{}, x);
}

static std::vector<double> complexTapeGrad(const std::vector<double>& x) {
    Tape tape;
    TapeBackend bk(tape);
    std::vector<Var> xv;
    xv.reserve(x.size());
    for (double v : x) xv.push_back(tape.input(v));
    Var y = complexFormula(bk, xv);
    tape.reverse(y);
    return tape.grads(xv);
}

static void testOperatorAnalyticDerivatives() {
    std::printf("-- operator analytic derivatives\n");
    const double x0 = 0.7;

    {  // add / sub / mul / div with constants
        Tape t;
        Var x = t.input(x0);
        Var y = (x * 3.0 + 2.0) / (x - 1.0) - 4.0 * x;
        t.reverse(y);
        double expect = (3.0 * (x0 - 1.0) - (3.0 * x0 + 2.0)) / ((x0 - 1.0) * (x0 - 1.0)) - 4.0;
        AD_CHECK_NEAR(t.grad(x), expect, 1e-12);
    }
    {  // exp / log
        Tape t;
        Var x = t.input(1.3);
        Var y = t.exp(x) + t.log(x);
        t.reverse(y);
        AD_CHECK_NEAR(t.grad(x), std::exp(1.3) + 1.0 / 1.3, 1e-12);
    }
    {  // sin / cos / tan / tanh
        Tape t;
        Var x = t.input(0.4);
        Var y = t.sin(x) * t.cos(x) + t.tan(x) + t.tanh(x);
        t.reverse(y);
        double expect = std::cos(0.4) * std::cos(0.4) - std::sin(0.4) * std::sin(0.4)
                        + 1.0 / (std::cos(0.4) * std::cos(0.4))
                        + (1.0 - std::tanh(0.4) * std::tanh(0.4));
        AD_CHECK_NEAR(t.grad(x), expect, 1e-12);
    }
    {  // pow: x^2.5 and (1+x)^3
        Tape t;
        Var x = t.input(1.5);
        Var y = pow(x, 2.5) + pow(1.0 + x, 3.0);
        t.reverse(y);
        double expect = 2.5 * std::pow(1.5, 1.5) + 3.0 * std::pow(2.5, 2.0);
        AD_CHECK_NEAR(t.grad(x), expect, 1e-11);
    }
    {  // unary neg and operator-overload mixed syntax
        Tape t;
        Var x = t.input(2.0);
        Var y = -x + 5.0 - 2.0 * x + x / 2.0;
        t.reverse(y);
        AD_CHECK_NEAR(t.grad(x), -1.0 - 2.0 + 0.5, 1e-12);
    }
    {  // forward eager values are recorded correctly
        Tape t;
        Var x = t.input(2.0);
        Var y = pow(t.exp(x), 0.5);  // exp(2)^0.5 = exp(1)
        AD_CHECK_NEAR(y.value(), std::exp(1.0), 1e-12);
        t.reverse(y);
        AD_CHECK_NEAR(t.grad(x), 0.5 * std::exp(1.0), 1e-12);
    }
}

static void testComplexVsCentralFD() {
    std::printf("-- complex coupled formula vs central finite differences\n");
    std::vector<double> x = {0.7, -0.4, 0.3};
    std::vector<double> gAd = complexTapeGrad(x);
    std::vector<double> gFd = adtest::centralGradient(complexDouble, x, 1e-5);
    double maxErr = 0.0;
    for (std::size_t j = 0; j < x.size(); ++j) {
        double err = std::abs(gAd[j] - gFd[j]);
        maxErr = std::max(maxErr, err);
        std::printf("  d f/d x[%zu]: tape=% .12g fd=% .12g err=%.3e\n",
                    j, gAd[j], gFd[j], err);
        AD_CHECK_NEAR(gAd[j], gFd[j], 1e-6);
    }
    AD_CHECK_LE(maxErr, 1e-6);
}

static void testPwlActivations() {
    std::printf("-- piecewise-linear activations\n");
    {  // ReLU gradient at x = 0.3 -> slope 1
        Tape t;
        Var x = t.input(0.3);
        Var y = t.relu(x);
        t.reverse(y);
        AD_CHECK_NEAR(y.value(), 0.3, 1e-15);
        AD_CHECK_NEAR(t.grad(x), 1.0, 1e-12);
    }
    {  // ReLU gradient at x = -0.7 -> slope 0
        Tape t;
        Var x = t.input(-0.7);
        Var y = t.relu(x);
        t.reverse(y);
        AD_CHECK_NEAR(t.grad(x), 0.0, 1e-12);
    }
    {  // custom 3-knot PWL with known slopes, point in middle segment
        PwlCurve curve({-2.0, 0.0, 2.0}, {-1.0, 1.0, 0.0});  // slopes 1, -0.5
        Tape t;
        Var x = t.input(1.0);  // in [0,2]: value 1 + (-0.5)*1 = 0.5, slope -0.5
        Var y = t.pwl(x, curve);
        AD_CHECK_NEAR(y.value(), 0.5, 1e-12);
        t.reverse(y);
        AD_CHECK_NEAR(t.grad(x), -0.5, 1e-12);
    }
    {  // leaky ReLU inside a coupled formula vs FD (point away from knot)
        auto build = [](double xv) {
            Tape t;
            Var x = t.input(xv);
            Var y = t.mul(t.pwl(x + 0.2, PwlCurve::leakyRelu(0.1)), t.sin(x));
            t.reverse(y);
            return t.grad(x);
        };
        auto f = [](double xv) {
            double z = xv + 0.2;
            double p = z >= 0 ? z : 0.1 * z;
            return p * std::sin(xv);
        };
        double xv = 0.9;
        double gAd = build(xv);
        double h = 1e-6;
        double gFd = (f(xv + h) - f(xv - h)) / (2 * h);
        AD_CHECK_NEAR(gAd, gFd, 1e-6);
    }
}

static void testTopologicalOrderAndMultiUse() {
    std::printf("-- topological ordering and shared parents\n");
    Tape t;
    Var x = t.input(1.2);
    Var y = t.add(x, x);  // same parent used twice
    Var z = t.mul(y, y);
    t.reverse(z);
    // z = (2x)^2 = 4 x^2 -> dz/dx = 8x
    AD_CHECK_NEAR(t.grad(x), 8.0 * 1.2, 1e-11);
    for (int i = 0; i < t.size(); ++i) {
        const Node& n = t.nodes[i];
        AD_CHECK(n.p0 < 0 || n.p0 < i);
        AD_CHECK(n.p1 < 0 || n.p1 < i);
    }
}

static void runTests() {
    testOperatorAnalyticDerivatives();
    testComplexVsCentralFD();
    testPwlActivations();
    testTopologicalOrderAndMultiUse();
}

AD_TEST_MAIN("test_tape")
