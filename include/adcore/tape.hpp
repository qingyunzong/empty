// adcore: a dependency-free (C++17 standard library only) embedded reverse-mode
// automatic differentiation kernel.
//
// The dynamic computation graph is a "tape": every recorded operator appends a
// Node carrying its eager forward value and its parent dependencies.  Reverse
// propagation is a single generic pass instantiated with either plain doubles
// (first-order adjoints) or a recording backend (Tape-of-Tape adjoint graph
// used for Hessian-vector products).
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace adcore {

enum class Op : std::uint8_t {
    Input,
    Const,
    Neg,
    Add,
    Sub,
    Mul,
    Div,
    Pow,
    Exp,
    Log,
    Sin,
    Cos,
    Tan,
    Tanh,
    Pwl
};

inline const char* opName(Op op) {
    switch (op) {
        case Op::Input: return "input";
        case Op::Const: return "const";
        case Op::Neg: return "neg";
        case Op::Add: return "add";
        case Op::Sub: return "sub";
        case Op::Mul: return "mul";
        case Op::Div: return "div";
        case Op::Pow: return "pow";
        case Op::Exp: return "exp";
        case Op::Log: return "log";
        case Op::Sin: return "sin";
        case Op::Cos: return "cos";
        case Op::Tan: return "tan";
        case Op::Tanh: return "tanh";
        case Op::Pwl: return "pwl";
    }
    return "?";
}

// Piecewise-linear activation defined by knots (xs strictly increasing).
// Evaluation interpolates linearly between knots and extrapolates with the
// end-segment slopes outside the knot range.  `slope(z)` returns the slope of
// the segment containing z (a step function; exact away from knots).
struct PwlCurve {
    std::vector<double> xs;
    std::vector<double> ys;

    PwlCurve() = default;
    PwlCurve(std::vector<double> knotsX, std::vector<double> knotsY)
        : xs(std::move(knotsX)), ys(std::move(knotsY)) {
        if (xs.size() != ys.size() || xs.size() < 2)
            throw std::invalid_argument("PwlCurve requires at least 2 matching knots");
        for (std::size_t i = 1; i < xs.size(); ++i)
            if (!(xs[i] > xs[i - 1]))
                throw std::invalid_argument("PwlCurve knot x coordinates must be strictly increasing");
    }

    static PwlCurve relu() {
        // Proper ReLU: flat slope 0 left of 0, slope 1 right of 0.
        return PwlCurve({-1.0, 0.0, 1.0}, {0.0, 0.0, 1.0});
    }
    static PwlCurve leakyRelu(double alpha) {
        if (alpha < 0.0 || alpha > 1.0)
            throw std::invalid_argument("leaky ReLU alpha should lie in [0,1]");
        return PwlCurve({-1.0, 0.0, 1.0}, {-alpha, 0.0, 1.0});
    }
    // A smooth-ish generic piecewise linear activator with explicit knots.
    static PwlCurve hardTanh(double lo = -1.0, double hi = 1.0) {
        return PwlCurve({lo, hi}, {lo, hi});
    }

    double eval(double z) const {
        if (z <= xs.front()) {
            double s = (ys[1] - ys[0]) / (xs[1] - xs[0]);
            return ys.front() + s * (z - xs.front());
        }
        if (z >= xs.back()) {
            double s = (ys.back() - ys[ys.size() - 2]) / (xs.back() - xs[xs.size() - 2]);
            return ys.back() + s * (z - xs.back());
        }
        std::size_t i = 1;
        while (i < xs.size() && z > xs[i]) ++i;
        double t = (z - xs[i - 1]) / (xs[i] - xs[i - 1]);
        return ys[i - 1] + t * (ys[i] - ys[i - 1]);
    }

    double slope(double z) const {
        if (z <= xs.front()) return (ys[1] - ys[0]) / (xs[1] - xs[0]);
        if (z >= xs.back())
            return (ys.back() - ys[ys.size() - 2]) / (xs.back() - xs[xs.size() - 2]);
        std::size_t i = 1;
        while (i < xs.size() && z > xs[i]) ++i;
        return (ys[i] - ys[i - 1]) / (xs[i] - xs[i - 1]);
    }
};

struct Node {
    double value = 0.0;   // eager forward value
    double adj = 0.0;     // first-order adjoint after reverse
    Op op = Op::Const;
    int p0 = -1;          // first parent (operand) node id
    int p1 = -1;          // second parent (operand) node id
    int curve = -1;       // PwlCurve index for Op::Pwl
};

class Tape;

// Handle to a tape node.  The owning Tape must outlive every Var handle.
struct Var {
    int id = -1;
    Tape* tape = nullptr;

    bool valid() const { return id >= 0 && tape != nullptr; }
    double value() const;
    double grad() const;
};

// First-order adjoint backend: plain doubles (the ordinary reverse pass).
struct DoubleBackend {
    using S = double;

    double one() const { return 1.0; }
    double constant(double v) const { return v; }
    double add(double a, double b) const { return a + b; }
    double sub(double a, double b) const { return a - b; }
    double neg(double a) const { return -a; }
    double mul(double a, double b) const { return a * b; }
    double div(double a, double b) const { return a / b; }
    double cos(double a) const { return std::cos(a); }
    double sin(double a) const { return std::sin(a); }
    double exp(double a) const { return std::exp(a); }
    double log(double a) const { return std::log(a); }
    double tan(double a) const { return std::tan(a); }
    double tanh(double a) const { return std::tanh(a); }
    double pwl(double a, const PwlCurve& curve) const { return curve.eval(a); }
    double pow(double a, double b) const { return std::pow(a, b); }
    double value(const Tape& t, int id) const;
};

// Recording backend: adjoint scalars are Var handles on a second tape.  When
// `mirror` is set, `value(t, id)` returns the mirrored primal value node.
struct TapeBackend {
    using S = Var;
    Tape& tape;
    const std::vector<Var>* mirror = nullptr;

    explicit TapeBackend(Tape& t, const std::vector<Var>* m = nullptr) : tape(t), mirror(m) {}

    Var one() const;
    Var constant(double v) const;
    Var add(Var a, Var b) const;
    Var sub(Var a, Var b) const;
    Var neg(Var a) const;
    Var mul(Var a, Var b) const;
    Var div(Var a, Var b) const;
    Var cos(Var a) const;
    Var sin(Var a) const;
    Var exp(Var a) const;
    Var log(Var a) const;
    Var tan(Var a) const;
    Var tanh(Var a) const;
    Var pwl(Var a, const PwlCurve& curve) const;
    Var pow(Var a, Var b) const;
    Var value(const Tape& t, int id) const;
};

// The dynamic computation tape.  Node ids are topological: every parent is
// created before its children, so reverse id order is a valid reverse
// topological order.
class Tape {
public:
    std::vector<Node> nodes;
    std::vector<PwlCurve> curves;

    Tape() = default;
    Tape(const Tape&) = delete;
    Tape& operator=(const Tape&) = delete;
    Tape(Tape&&) noexcept = default;
    Tape& operator=(Tape&&) noexcept = default;

    int size() const { return static_cast<int>(nodes.size()); }

    Var input(double value) {
        Node n;
        n.value = value;
        n.op = Op::Input;
        nodes.push_back(n);
        return Var{static_cast<int>(nodes.size()) - 1, this};
    }

    Var constant(double value) {
        Node n;
        n.value = value;
        n.op = Op::Const;
        nodes.push_back(n);
        return Var{static_cast<int>(nodes.size()) - 1, this};
    }

    int addCurve(PwlCurve curve) {
        curves.push_back(std::move(curve));
        return static_cast<int>(curves.size()) - 1;
    }

    Var recordUnary(Op op, Var a, double value, int curveId = -1) {
        Node n;
        n.value = value;
        n.op = op;
        n.p0 = a.id;
        n.curve = curveId;
        nodes.push_back(n);
        return Var{static_cast<int>(nodes.size()) - 1, this};
    }

    Var recordBinary(Op op, Var a, Var b, double value) {
        Node n;
        n.value = value;
        n.op = op;
        n.p0 = a.id;
        n.p1 = b.id;
        nodes.push_back(n);
        return Var{static_cast<int>(nodes.size()) - 1, this};
    }

    Var neg(Var a) { return recordUnary(Op::Neg, a, -nodes[a.id].value); }
    Var add(Var a, Var b) {
        return recordBinary(Op::Add, a, b, nodes[a.id].value + nodes[b.id].value);
    }
    Var sub(Var a, Var b) {
        return recordBinary(Op::Sub, a, b, nodes[a.id].value - nodes[b.id].value);
    }
    Var mul(Var a, Var b) {
        return recordBinary(Op::Mul, a, b, nodes[a.id].value * nodes[b.id].value);
    }
    Var div(Var a, Var b) {
        return recordBinary(Op::Div, a, b, nodes[a.id].value / nodes[b.id].value);
    }
    Var pow(Var a, Var b) {
        return recordBinary(Op::Pow, a, b, std::pow(nodes[a.id].value, nodes[b.id].value));
    }
    Var exp(Var a) { return recordUnary(Op::Exp, a, std::exp(nodes[a.id].value)); }
    Var log(Var a) { return recordUnary(Op::Log, a, std::log(nodes[a.id].value)); }
    Var sin(Var a) { return recordUnary(Op::Sin, a, std::sin(nodes[a.id].value)); }
    Var cos(Var a) { return recordUnary(Op::Cos, a, std::cos(nodes[a.id].value)); }
    Var tan(Var a) { return recordUnary(Op::Tan, a, std::tan(nodes[a.id].value)); }
    Var tanh(Var a) { return recordUnary(Op::Tanh, a, std::tanh(nodes[a.id].value)); }

    Var pwl(Var a, const PwlCurve& curve) {
        int cid = addCurve(curve);
        return recordUnary(Op::Pwl, a, curves[cid].eval(nodes[a.id].value), cid);
    }
    Var relu(Var a) { return pwl(a, PwlCurve::relu()); }

    // ---- pruning ---------------------------------------------------------
    // keep[i] == true iff node i is an ancestor of `out` AND a descendant of
    // at least one variable in X (the bidirectional effective subgraph).
    std::vector<char> pruneMask(const Var& out, const std::vector<Var>& X) const;

    struct PruneReport {
        std::vector<char> keep;
        int total = 0;
        int kept = 0;
        int ancestorsOfOutput = 0;
        int descendantsOfX = 0;
    };
    PruneReport prune(const Var& out, const std::vector<Var>& X) const;

    // ---- first-order reverse --------------------------------------------
    void reverse(const Var& out, const std::vector<char>* keep = nullptr);
    void reverseSeeded(const std::vector<Var>& outputs, const std::vector<double>& seed,
                       const std::vector<char>* keep = nullptr);
    // Bidirectional pruning followed by the reverse pass; returns grads for X.
    std::vector<double> reversePruned(const Var& out, const std::vector<Var>& X);

    double grad(const Var& x) const { return nodes[x.id].adj; }
    std::vector<double> grads(const std::vector<Var>& X) const {
        std::vector<double> g;
        g.reserve(X.size());
        for (const Var& x : X) g.push_back(nodes[x.id].adj);
        return g;
    }

    // ---- higher order: Tape-of-Tape Hessian-vector product --------------
    // Hv = grad_x( grad(f,x) . v ).  The first-order adjoint propagation is
    // recorded as a differentiable subgraph on a second tape; reversing that
    // tape seeded by v yields the exact HVP.  When `keep` is non-null the same
    // bidirectional pruning mask is applied to the adjoint subgraph.
    std::vector<double> hvp(const Var& out, const std::vector<Var>& X,
                            const std::vector<double>& v,
                            const std::vector<char>* keep = nullptr) const;
};

inline double Var::value() const { return tape->nodes[id].value; }
inline double Var::grad() const { return tape->nodes[id].adj; }

inline double DoubleBackend::value(const Tape& t, int id) const { return t.nodes[id].value; }

inline Var TapeBackend::one() const { return tape.constant(1.0); }
inline Var TapeBackend::constant(double v) const { return tape.constant(v); }
inline Var TapeBackend::add(Var a, Var b) const { return tape.add(a, b); }
inline Var TapeBackend::sub(Var a, Var b) const { return tape.sub(a, b); }
inline Var TapeBackend::neg(Var a) const { return tape.neg(a); }
inline Var TapeBackend::mul(Var a, Var b) const { return tape.mul(a, b); }
inline Var TapeBackend::div(Var a, Var b) const { return tape.div(a, b); }
inline Var TapeBackend::cos(Var a) const { return tape.cos(a); }
inline Var TapeBackend::sin(Var a) const { return tape.sin(a); }
inline Var TapeBackend::exp(Var a) const { return tape.exp(a); }
inline Var TapeBackend::log(Var a) const { return tape.log(a); }
inline Var TapeBackend::tan(Var a) const { return tape.tan(a); }
inline Var TapeBackend::tanh(Var a) const { return tape.tanh(a); }
inline Var TapeBackend::pwl(Var a, const PwlCurve& curve) const { return tape.pwl(a, curve); }
inline Var TapeBackend::pow(Var a, Var b) const { return tape.pow(a, b); }
inline Var TapeBackend::value(const Tape&, int id) const { return (*mirror)[id]; }

// Generic reverse (adjoint) propagation.  `adj` is pre-sized to tape size and
// pre-seeded by the caller (output seed for first order, the constant-one
// output adjoint for the recorded adjoint graph).  The pass visits nodes in
// reverse id order and distributes local derivatives to parents.  When `keep`
// is non-null, only kept nodes are propagated and contributions into pruned
// parents are dropped (zero adjoint propagation for dead/unrelated nodes).
template <class Backend>
void reversePass(const Tape& t, const std::vector<char>* keep, Backend& bk,
                 std::vector<typename Backend::S>& adj) {
    using S = typename Backend::S;
    const int n = t.size();

    auto accumulate = [&](int parent, S contribution) {
        if (parent < 0) return;
        if (keep != nullptr && !(*keep)[parent]) return;
        adj[parent] = bk.add(adj[parent], contribution);
    };

    for (int i = n - 1; i >= 0; --i) {
        if (keep != nullptr && !(*keep)[i]) continue;
        const Node& nd = t.nodes[i];
        const S ai = adj[i];

        switch (nd.op) {
            case Op::Input:
            case Op::Const:
                break;

            case Op::Neg:
                // d(-a)/da = -1
                accumulate(nd.p0, bk.neg(ai));
                break;

            case Op::Add:
                accumulate(nd.p0, ai);
                accumulate(nd.p1, ai);
                break;

            case Op::Sub:
                accumulate(nd.p0, ai);
                accumulate(nd.p1, bk.neg(ai));
                break;

            case Op::Mul: {
                // i = p0 * p1 : d/dp0 = value(p1), d/dp1 = value(p0)
                accumulate(nd.p0, bk.mul(ai, bk.value(t, nd.p1)));
                accumulate(nd.p1, bk.mul(ai, bk.value(t, nd.p0)));
                break;
            }

            case Op::Div: {
                // i = p0 / p1 : d/dp0 = 1/p1 ; d/dp1 = -p0/p1^2 = -i/p1
                S vp1 = bk.value(t, nd.p1);
                accumulate(nd.p0, bk.mul(ai, bk.div(bk.one(), vp1)));
                accumulate(nd.p1, bk.mul(ai, bk.neg(bk.div(bk.value(t, i), vp1))));
                break;
            }

            case Op::Pow: {
                // i = p0 ^ p1 (base^exponent)
                S base = bk.value(t, nd.p0);
                S expo = bk.value(t, nd.p1);
                S self = bk.value(t, i);
                // d/d base = expo * base^(expo-1) = expo * self / base
                S dBase = bk.mul(expo, bk.div(self, base));
                accumulate(nd.p0, bk.mul(ai, dBase));
                // d/d exponent = self * log(base)
                S dExpo = bk.mul(self, bk.log(base));
                accumulate(nd.p1, bk.mul(ai, dExpo));
                break;
            }

            case Op::Exp:
                // d exp(a)/da = exp(a) = value(i)
                accumulate(nd.p0, bk.mul(ai, bk.value(t, i)));
                break;

            case Op::Log:
                // d log(a)/da = 1/a
                accumulate(nd.p0, bk.mul(ai, bk.div(bk.one(), bk.value(t, nd.p0))));
                break;

            case Op::Sin:
                accumulate(nd.p0, bk.mul(ai, bk.cos(bk.value(t, nd.p0))));
                break;

            case Op::Cos:
                accumulate(nd.p0, bk.mul(ai, bk.neg(bk.sin(bk.value(t, nd.p0)))));
                break;

            case Op::Tan: {
                // d tan(a)/da = sec^2(a) = 1 / cos(a)^2
                S c = bk.cos(bk.value(t, nd.p0));
                accumulate(nd.p0, bk.mul(ai, bk.div(bk.one(), bk.mul(c, c))));
                break;
            }

            case Op::Tanh: {
                // d tanh(a)/da = 1 - tanh(a)^2 = 1 - value(i)^2
                S th = bk.value(t, i);
                accumulate(nd.p0, bk.mul(ai, bk.sub(bk.one(), bk.mul(th, th))));
                break;
            }

            case Op::Pwl: {
                // Piecewise-linear local derivative is the segment slope at
                // the forward point; treated as the local Jacobian entry
                // (constant w.r.t. perturbations that stay in the segment).
                const PwlCurve& curve = t.curves[nd.curve];
                double slope = curve.slope(t.nodes[nd.p0].value);
                accumulate(nd.p0, bk.mul(ai, bk.constant(slope)));
                break;
            }
        }
    }
}

inline Tape::PruneReport Tape::prune(const Var& out, const std::vector<Var>& X) const {
    const int n = size();
    PruneReport report;
    report.total = n;
    report.keep.assign(n, 0);

    std::vector<char> ancOut(n, 0), descX(n, 0);

    // Ancestors of the scalar output (walk parent edges backwards).
    std::vector<int> stack;
    stack.push_back(out.id);
    ancOut[out.id] = 1;
    while (!stack.empty()) {
        int i = stack.back();
        stack.pop_back();
        const Node& nd = nodes[i];
        if (nd.p0 >= 0 && !ancOut[nd.p0]) { ancOut[nd.p0] = 1; stack.push_back(nd.p0); }
        if (nd.p1 >= 0 && !ancOut[nd.p1]) { ancOut[nd.p1] = 1; stack.push_back(nd.p1); }
    }

    // Children adjacency, then descendants of the requested input set.
    std::vector<std::vector<int>> children(n);
    for (int i = 0; i < n; ++i) {
        if (nodes[i].p0 >= 0) children[nodes[i].p0].push_back(i);
        if (nodes[i].p1 >= 0 && nodes[i].p1 != nodes[i].p0)
            children[nodes[i].p1].push_back(i);
    }
    for (const Var& x : X) {
        if (x.id < 0 || x.id >= n) throw std::invalid_argument("prune: unknown input Var");
        if (!descX[x.id]) {
            descX[x.id] = 1;
            stack.push_back(x.id);
        }
    }
    while (!stack.empty()) {
        int i = stack.back();
        stack.pop_back();
        for (int c : children[i])
            if (!descX[c]) { descX[c] = 1; stack.push_back(c); }
    }

    for (int i = 0; i < n; ++i) {
        report.keep[i] = static_cast<char>(ancOut[i] && descX[i]);
        report.kept += report.keep[i];
        report.ancestorsOfOutput += ancOut[i];
        report.descendantsOfX += descX[i];
    }
    return report;
}

inline std::vector<char> Tape::pruneMask(const Var& out, const std::vector<Var>& X) const {
    return prune(out, X).keep;
}

inline void Tape::reverseSeeded(const std::vector<Var>& outputs,
                               const std::vector<double>& seed,
                               const std::vector<char>* keep) {
    if (outputs.size() != seed.size())
        throw std::invalid_argument("reverseSeeded: outputs/seed size mismatch");
    std::vector<double> adj(nodes.size(), 0.0);
    for (std::size_t k = 0; k < outputs.size(); ++k) {
        if (outputs[k].id < 0 || outputs[k].id >= size())
            throw std::invalid_argument("reverseSeeded: unknown output Var");
        adj[outputs[k].id] = seed[k];
    }
    DoubleBackend backend;
    reversePass(*this, keep, backend, adj);
    for (int i = 0; i < size(); ++i) nodes[i].adj = adj[i];
}

inline void Tape::reverse(const Var& out, const std::vector<char>* keep) {
    reverseSeeded({out}, {1.0}, keep);
}

inline std::vector<double> Tape::reversePruned(const Var& out,
                                              const std::vector<Var>& X) {
    std::vector<char> keep = pruneMask(out, X);
    reverse(out, &keep);
    return grads(X);
}

inline std::vector<double> Tape::hvp(const Var& out, const std::vector<Var>& X,
                                     const std::vector<double>& v,
                                     const std::vector<char>* keep) const {
    if (X.size() != v.size())
        throw std::invalid_argument("hvp: X and v must have the same size");
    const int n = size();

    // Second tape: mirror the primal forward graph.  Requested X nodes become
    // differentiable inputs on t2; every other primal leaf (constants or
    // parameters outside X) is mirrored as a fixed constant.
    Tape t2;
    std::vector<Var> mirror(n);
    std::vector<char> isX(n, 0);
    for (const Var& x : X) {
        if (x.id < 0 || x.id >= n) throw std::invalid_argument("hvp: unknown input Var");
        isX[x.id] = 1;
    }

    for (int i = 0; i < n; ++i) {
        const Node& nd = nodes[i];
        if (nd.op == Op::Input) {
            mirror[i] = isX[i] ? t2.input(nd.value) : t2.constant(nd.value);
        } else if (nd.op == Op::Const) {
            mirror[i] = t2.constant(nd.value);
        } else {
            switch (nd.op) {
                case Op::Neg: mirror[i] = t2.neg(mirror[nd.p0]); break;
                case Op::Add: mirror[i] = t2.add(mirror[nd.p0], mirror[nd.p1]); break;
                case Op::Sub: mirror[i] = t2.sub(mirror[nd.p0], mirror[nd.p1]); break;
                case Op::Mul: mirror[i] = t2.mul(mirror[nd.p0], mirror[nd.p1]); break;
                case Op::Div: mirror[i] = t2.div(mirror[nd.p0], mirror[nd.p1]); break;
                case Op::Pow: mirror[i] = t2.pow(mirror[nd.p0], mirror[nd.p1]); break;
                case Op::Exp: mirror[i] = t2.exp(mirror[nd.p0]); break;
                case Op::Log: mirror[i] = t2.log(mirror[nd.p0]); break;
                case Op::Sin: mirror[i] = t2.sin(mirror[nd.p0]); break;
                case Op::Cos: mirror[i] = t2.cos(mirror[nd.p0]); break;
                case Op::Tan: mirror[i] = t2.tan(mirror[nd.p0]); break;
                case Op::Tanh: mirror[i] = t2.tanh(mirror[nd.p0]); break;
                case Op::Pwl: mirror[i] = t2.pwl(mirror[nd.p0], curves[nd.curve]); break;
                default: throw std::runtime_error("hvp: cannot mirror leaf op");
            }
        }
    }

    // Record the first-order adjoint propagation as a differentiable subgraph
    // on t2 (Tape-of-Tape).  adj2[i] is the t2 expression for the adjoint of
    // primal node i.
    TapeBackend recording(t2, &mirror);
    std::vector<Var> adj2(n);
    for (int i = 0; i < n; ++i) adj2[i] = t2.constant(0.0);
    adj2[out.id] = t2.constant(1.0);
    reversePass(*this, keep, recording, adj2);

    // q = grad(f, X) . v  (a scalar on t2); reversing t2 gives H v.
    Var q = t2.constant(0.0);
    for (std::size_t j = 0; j < X.size(); ++j) {
        Var gj = adj2[X[j].id];
        q = t2.add(q, t2.mul(gj, t2.constant(v[j])));
    }
    t2.reverse(q);

    std::vector<double> hv(X.size());
    for (std::size_t j = 0; j < X.size(); ++j)
        hv[j] = t2.nodes[mirror[X[j].id].id].adj;
    return hv;
}

// ---- convenient operator syntax for direct tape construction -------------
inline Var operator-(Var a) { return a.tape->neg(a); }
inline Var operator+(Var a, Var b) { return a.tape->add(a, b); }
inline Var operator-(Var a, Var b) { return a.tape->sub(a, b); }
inline Var operator*(Var a, Var b) { return a.tape->mul(a, b); }
inline Var operator/(Var a, Var b) { return a.tape->div(a, b); }

inline Var operator+(Var a, double d) { return a.tape->add(a, a.tape->constant(d)); }
inline Var operator+(double d, Var a) { return a.tape->add(a.tape->constant(d), a); }
inline Var operator-(Var a, double d) { return a.tape->sub(a, a.tape->constant(d)); }
inline Var operator-(double d, Var a) { return a.tape->sub(a.tape->constant(d), a); }
inline Var operator*(Var a, double d) { return a.tape->mul(a, a.tape->constant(d)); }
inline Var operator*(double d, Var a) { return a.tape->mul(a.tape->constant(d), a); }
inline Var operator/(Var a, double d) { return a.tape->div(a, a.tape->constant(d)); }
inline Var operator/(double d, Var a) { return a.tape->div(a.tape->constant(d), a); }

inline Var exp(Var a) { return a.tape->exp(a); }
inline Var log(Var a) { return a.tape->log(a); }
inline Var sin(Var a) { return a.tape->sin(a); }
inline Var cos(Var a) { return a.tape->cos(a); }
inline Var tan(Var a) { return a.tape->tan(a); }
inline Var tanh(Var a) { return a.tape->tanh(a); }
inline Var pow(Var a, Var b) { return a.tape->pow(a, b); }
inline Var pow(Var a, double b) { return a.tape->pow(a, a.tape->constant(b)); }

}  // namespace adcore
