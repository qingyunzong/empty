#include "adcore/tape.hpp"
#include "fd.hpp"
#include "test_util.hpp"

#include <cmath>
#include <cstdio>
#include <vector>

using namespace adcore;

// Graph shape:
//   x (target input) -- useful path u = x^2 + sin(x) --> y = u + w
//   z (excluded input) -- unrelated path w = z*z ---------------------^
//   x -- dead branch d = 5*x + cos(x)  (never reaches y)
//   p (constant-ish input not in X) -- q = p*2 -- feeds u via addition
// The effective subgraph for (y, X={x}) must be Anc(y) ∩ Desc({x}).
struct PruneGraph {
    Tape tape;
    Var x, z, p, y, u, w, dead, q;
    std::vector<Var> X;

    PruneGraph(double xv, double zv, double pv) {
        x = tape.input(xv);
        z = tape.input(zv);
        p = tape.input(pv);
        X = {x};

        q = tape.mul(p, tape.constant(2.0));          // depends only on p
        Var uCore = tape.add(tape.mul(x, x), tape.sin(x));
        u = tape.add(uCore, q);                        // u depends on x and p
        w = tape.mul(z, z);                            // depends only on z
        y = tape.add(u, w);                             // scalar output

        dead = tape.add(tape.mul(tape.constant(5.0), x), tape.cos(x));  // dead
    }
};

static void testMaskStructure() {
    std::printf("-- pruning mask structure\n");
    PruneGraph g(0.8, -1.1, 0.3);
    auto report = g.tape.prune(g.y, g.X);
    const auto& keep = report.keep;

    AD_CHECK(keep[g.y.id] == 1);
    AD_CHECK(keep[g.x.id] == 1);
    AD_CHECK(keep[g.u.id] == 1);
    AD_CHECK(keep[g.tape.nodes[g.u.id].p0] == 1);  // uCore = x^2 + sin(x)

    // z and w are ancestors of y but NOT descendants of X={x}.
    AD_CHECK(keep[g.z.id] == 0);
    AD_CHECK(keep[g.w.id] == 0);

    // p and q are ancestors of y (through u) but not descendants of x.
    AD_CHECK(keep[g.p.id] == 0);
    AD_CHECK(keep[g.q.id] == 0);

    // dead branch d is a descendant of x but NOT an ancestor of y.
    AD_CHECK(keep[g.dead.id] == 0);
    // its children ops are likewise excluded
    int deadMul = g.tape.nodes[g.dead.id].p0;  // 5*x node
    int deadCos = g.tape.nodes[g.dead.id].p1;  // cos(x) node
    AD_CHECK(keep[deadMul] == 0);
    AD_CHECK(keep[deadCos] == 0);

    std::printf("  total=%d kept=%d ancY=%d descX=%d\n", report.total, report.kept,
                report.ancestorsOfOutput, report.descendantsOfX);
    AD_CHECK_GE(report.kept, 4);
    AD_CHECK_LE(report.kept, report.total);
}

static void testPrunedGradientsMatchFull() {
    std::printf("-- pruned reverse matches full Tape reverse for X\n");
    std::vector<double> xs = {0.8, 0.3, 1.7, -0.6, 1.2};
    for (double xv : xs) {
        // Full reverse on the whole graph.
        PruneGraph full(xv, -1.1, 0.3);
        full.tape.reverse(full.y);
        double gxFull = full.tape.grad(full.x);
        double gzFull = full.tape.grad(full.z);
        double gpFull = full.tape.grad(full.p);
        double gDeadFull = full.tape.grad(full.dead);

        // Pruned reverse.
        PruneGraph pr(xv, -1.1, 0.3);
        auto mask = pr.tape.pruneMask(pr.y, pr.X);
        pr.tape.reverse(pr.y, &mask);
        double gxPruned = pr.tape.grad(pr.x);
        double gzPruned = pr.tape.grad(pr.z);
        double gpPruned = pr.tape.grad(pr.p);
        double gDeadPruned = pr.tape.grad(pr.dead);

        // The requested gradient w.r.t. X is identical.
        AD_CHECK_NEAR(gxPruned, gxFull, 1e-14);

        // Unrelated / dead nodes receive ZERO adjoint propagation under pruning,
        // even though a full reverse would propagate into z and p.
        AD_CHECK_NEAR(gzPruned, 0.0, 1e-15);
        AD_CHECK_NEAR(gpPruned, 0.0, 1e-15);
        AD_CHECK_NEAR(gDeadPruned, 0.0, 1e-15);

        // Sanity: full reverse indeed gives nonzero adjoints for z and p and
        // zero for the dead branch (proving the test graph is meaningful).
        AD_CHECK_NEAR(gzFull, 2.0 * (-1.1), 1e-12);   // y += z^2
        AD_CHECK_NEAR(gpFull, 2.0, 1e-12);            // q = 2p, u += q
        AD_CHECK_NEAR(gDeadFull, 0.0, 1e-15);

        // Analytic gradient of y w.r.t. x:
        //   u = x^2 + sin(x) + 2p ; y = u + z^2 ; dead unused
        double gxAnalytic = 2.0 * xv + std::cos(xv);
        AD_CHECK_NEAR(gxPruned, gxAnalytic, 1e-12);

        // Against central finite differences of y(x) with z,p fixed.
        auto f = [](double x) {
            double z = -1.1, p = 0.3;
            double u = x * x + std::sin(x) + 2.0 * p;
            double w = z * z;
            double dead = 5.0 * x + std::cos(x);  // intentionally unused
            (void)dead;
            return u + w;
        };
        double h = 1e-6;
        double gxFd = (f(xv + h) - f(xv - h)) / (2 * h);
        AD_CHECK_NEAR(gxPruned, gxFd, 1e-6);
        std::printf("  x=% .2f gx pruned=% .10g analytic=% .10g fd=% .10g\n",
                    xv, gxPruned, gxAnalytic, gxFd);
    }
}

static void testPruneEmptyEffectiveSubgraph() {
    std::printf("-- output independent of X -> all X gradients zero\n");
    Tape t;
    Var x = t.input(1.0);
    Var z = t.input(2.0);
    Var y = t.mul(z, z);  // y does not depend on x
    std::vector<Var> X = {x};
    auto report = t.prune(y, X);
    AD_CHECK(report.kept == 0);
    t.reverse(y, &report.keep);
    AD_CHECK_NEAR(t.grad(x), 0.0, 1e-15);
    AD_CHECK_NEAR(t.grad(z), 0.0, 1e-15);  // pruned pass propagates nothing

    // The same graph under a full reverse gives the expected z derivative.
    Tape t2;
    Var x2 = t2.input(1.0);
    Var z2 = t2.input(2.0);
    Var y2 = t2.mul(z2, z2);
    t2.reverse(y2);
    AD_CHECK_NEAR(t2.grad(z2), 4.0, 1e-12);
    AD_CHECK_NEAR(t2.grad(x2), 0.0, 1e-15);
}

static void testPruneSubsetOfInputs() {
    std::printf("-- pruning with a subset X keeps only relevant lineage\n");
    Tape t;
    Var a = t.input(0.5);
    Var b = t.input(0.7);
    Var c = t.input(0.9);
    Var y = t.add(t.mul(a, b), t.sin(c));  // depends on all three
    std::vector<Var> X = {a};              // only ask for a
    auto mask = t.pruneMask(y, X);
    t.reverse(y, &mask);
    AD_CHECK_NEAR(t.grad(a), b.value(), 1e-12);   // d(ab)/da = b
    AD_CHECK_NEAR(t.grad(b), 0.0, 1e-15);
    AD_CHECK_NEAR(t.grad(c), 0.0, 1e-15);
    // mask keeps y, mul, a; excludes b and the sin(c) lineage
    AD_CHECK(mask[y.id] == 1);
    AD_CHECK(mask[a.id] == 1);
    AD_CHECK(mask[b.id] == 0);
    AD_CHECK(mask[c.id] == 0);
}

static void testReversePrunedConvenience() {
    std::printf("-- reversePruned(y, X) one-call workflow\n");
    Tape t;
    Var x = t.input(0.6);
    Var z = t.input(1.0);
    Var y = t.add(t.mul(x, x), t.mul(z, z));
    std::vector<Var> X = {x};
    std::vector<double> g = t.reversePruned(y, X);
    AD_CHECK(g.size() == 1);
    AD_CHECK_NEAR(g[0], 2.0 * 0.6, 1e-12);
    AD_CHECK_NEAR(t.grad(z), 0.0, 1e-15);  // z not in X -> pruned lineage
}

static void runTests() {
    testMaskStructure();
    testPrunedGradientsMatchFull();
    testPruneEmptyEffectiveSubgraph();
    testPruneSubsetOfInputs();
    testReversePrunedConvenience();
}

AD_TEST_MAIN("test_prune")
