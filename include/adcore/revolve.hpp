// Griewank-Walther `Revolve` binomial optimal checkpointing scheduler and the
// checkpointed reverse-AD chain driver built on top of the Tape kernel.
//
// The scheduler compiles the binomial checkpointing recurrence into a stream of
// classic Revolve-style actions (Store / Release / Restore / Forward / UTurn,
// the last one corresponding to Alg. 799 FIRSTTURN/YOUTURN: record a segment
// tape and immediately reverse it).  At most S complete state copies are live
// at any instant; the driver counts the resident slots itself.
#pragma once

#include "tape.hpp"

#include <algorithm>
#include <cstddef>
#include <functional>
#include <limits>
#include <stdexcept>
#include <vector>

namespace adcore {

enum class RevActionType {
    Store,    // snapshot the live state at `pos` into slot `slot`
    Release,  // slot `slot` is no longer needed (copy can be discarded)
    Restore,  // load the state held in slot `slot`
    Forward,  // plain (double) forward steps over [start, end)
    UTurn     // tape + adjoint reverse of segment [start, end)
};

struct RevAction {
    RevActionType type = RevActionType::Forward;
    int slot = -1;
    int pos = -1;
    int start = 0;
    int end = 0;

    static RevAction store(int s, int p) {
        RevAction a; a.type = RevActionType::Store; a.slot = s; a.pos = p; return a;
    }
    static RevAction release(int s) {
        RevAction a; a.type = RevActionType::Release; a.slot = s; return a;
    }
    static RevAction restore(int s) {
        RevAction a; a.type = RevActionType::Restore; a.slot = s; return a;
    }
    static RevAction forward(int a, int b) {
        RevAction x; x.type = RevActionType::Forward; x.start = a; x.end = b; return x;
    }
    static RevAction uturn(int a, int b) {
        RevAction x; x.type = RevActionType::UTurn; x.start = a; x.end = b; return x;
    }
};

// Binomial capacity beta(s, r) = C(s+r, s), built stepwise with exact integer
// division (same recurrence as the RevolveF9X `range` loop).
inline long long binomialCapacity(int slots, int level) {
    long long value = 1;
    for (int i = 1; i <= level; ++i) value = value * (slots + i) / i;
    return value;
}

// Canonical Griewank-Walther / RevolveF9X theoretical forward-recomputation
// overhead bound (`forwdCount` / `rvfactor`, bundle = 1):
//   r = min { r : C(S+r, S) >= L }, R = C(S+r, S),
//   bound = r*L - R*r/(S+1).
// This is the published binomial optimal overhead figure for the schedule.
inline long long revolveOverheadBound(int L, int S) {
    if (L <= 1) return 0;
    if (S <= 0) throw std::invalid_argument("revolveOverheadBound: need S >= 1");
    int reps = 0;
    long long range = 1;
    while (range < L) {
        ++reps;
        range = range * static_cast<long long>(reps + S) / reps;
    }
    return static_cast<long long>(reps) * L - range * reps / (S + 1);
}

struct RevolvePlan {
    int L = 0;
    int S = 0;
    int binomialLevel = 0;          // minimal r with C(S+r, S) >= L
    int peakSlots = 0;              // scheduler-side concurrent slot peak
    long long optimalRecompute = 0; // DP optimum total reverse recompute (steps)
    long long uturnSteps = 0;       // sum of UTurn segment lengths (tape re-records)
    long long rebuildForwardSteps = 0; // nested plain rebuild steps (binomial overhead)
    long long overheadBound = 0;    // canonical Revolve binomial overhead bound
    std::vector<RevAction> actions;
};

// Builds the binomial optimal checkpointing action plan for L chain steps and
// at most S resident complete state copies.  The recursive decomposition is
// the binomial (Pascal) checkpointing dynamic program; split points are chosen
// by memoized minimization of total recomputed steps, which yields the optimal
// Revolve-family schedule for the segment-tape execution model.
class RevolveScheduler {
public:
    explicit RevolveScheduler(int L, int S) : L_(L), S_(S) {
        if (L_ < 1) throw std::invalid_argument("RevolveScheduler: L must be >= 1");
        if (S_ < 1) throw std::invalid_argument("RevolveScheduler: S must be >= 1");
    }

    RevolvePlan build() {
        RevolvePlan plan;
        plan.L = L_;
        plan.S = S_;
        plan.overheadBound = revolveOverheadBound(L_, S_);

        plan.binomialLevel = 0;
        while (binomialCapacity(S_, plan.binomialLevel) < L_) ++plan.binomialLevel;

        plan.optimalRecompute = dpCost(L_, S_ - 1);

        std::vector<char> used(S_, 0);
        int resident = 0;
        auto allocSlot = [&]() -> int {
            for (int s = 0; s < S_; ++s) {
                if (!used[s]) {
                    used[s] = 1;
                    ++resident;
                    plan.peakSlots = std::max(plan.peakSlots, resident);
                    return s;
                }
            }
            throw std::runtime_error("RevolveScheduler: checkpoint slot exhaustion");
        };
        auto freeSlot = [&](int s) {
            if (used[s]) { used[s] = 0; --resident; }
        };

        // The initial state at position 0 is the first resident checkpoint.
        used[0] = 1;
        resident = 1;
        plan.peakSlots = 1;
        plan.actions.push_back(RevAction::store(0, 0));
        // Single base forward sweep over all L steps (plain double mode).
        plan.actions.push_back(RevAction::forward(0, L_));

        buildRec(L_, S_ - 1, 0, 0, plan, used, allocSlot, freeSlot);

        plan.actions.push_back(RevAction::release(0));
        freeSlot(0);
        return plan;
    }

    // Independent memoized optimum of the binomial recursion (exposed for
    // tests / callers that want the theoretical bound without the plan).
    static long long optimalRecompute(int L, int S) {
        if (S < 1) throw std::invalid_argument("optimalRecompute: S >= 1");
        return OptDP::cost(L, S - 1);
    }

    // Canonical Griewank-Walther binomial-stride schedule: recursive Pascal
    // decomposition C(q+r,q) = C(q-1+r,q-1) + C(q+r-1,q) that emits sectors
    // whose lengths are successive binomial coefficients.  Compared with the
    // recompute-minimal DP plan this keeps every UTurn segment short (bounded
    // binomial sectors) at the cost of the canonical nested recomputation, and
    // its rebuild overhead stays within `revolveOverheadBound`.
    RevolvePlan buildBinomial() {
        RevolvePlan plan;
        plan.L = L_;
        plan.S = S_;
        plan.overheadBound = revolveOverheadBound(L_, S_);
        plan.optimalRecompute = OptDP::cost(L_, S_ - 1);

        plan.binomialLevel = 0;
        while (binomialCapacity(S_, plan.binomialLevel) < L_) ++plan.binomialLevel;

        std::vector<char> used(S_, 0);
        int resident = 0;
        auto allocSlot = [&]() -> int {
            for (int s = 0; s < S_; ++s)
                if (!used[s]) {
                    used[s] = 1;
                    ++resident;
                    plan.peakSlots = std::max(plan.peakSlots, resident);
                    return s;
                }
            throw std::runtime_error("RevolveScheduler: checkpoint slot exhaustion");
        };
        auto freeSlot = [&](int s) {
            if (used[s]) { used[s] = 0; --resident; }
        };

        used[0] = 1;
        resident = 1;
        plan.peakSlots = 1;
        plan.actions.push_back(RevAction::store(0, 0));
        plan.actions.push_back(RevAction::forward(0, L_));

        std::function<void(int, int, int, int, int)> rec =
            [&](int n, int q, int level, int entrySlot, int lo) {
                if (n <= 1 || q <= 0) {
                    plan.actions.push_back(RevAction::restore(entrySlot));
                    plan.actions.push_back(RevAction::uturn(lo, lo + n));
                    plan.uturnSteps += n;
                    return;
                }
                long long cap = binomialCapacity(q, level);  // C(q+level, q)
                int topLen = std::min(n - 1, std::max(1, static_cast<int>(cap)));
                int botLen = n - topLen;
                if (botLen < 1) { topLen = n - 1; botLen = 1; }
                int split = lo + botLen;
                int splitSlot = allocSlot();

                plan.actions.push_back(RevAction::restore(entrySlot));
                plan.actions.push_back(RevAction::forward(lo, split));
                plan.rebuildForwardSteps += botLen;
                plan.actions.push_back(RevAction::store(splitSlot, split));

                rec(topLen, q - 1, level, splitSlot, split);
                plan.actions.push_back(RevAction::release(splitSlot));
                freeSlot(splitSlot);
                rec(botLen, q, std::max(0, level - 1), entrySlot, lo);
            };

        rec(L_, S_ - 1, plan.binomialLevel, 0, 0);
        plan.actions.push_back(RevAction::release(0));
        freeSlot(0);
        return plan;
    }

private:
    // Memoized recurrence:
    //   C(n, q) = n                      if n<=1 or q==0  (one UTurn of n)
    //   C(n, q) = min_{1<=k<n} [ k + C(n-k, q-1) + C(k, q) ]
    // The `k` term rebuilds the split checkpoint (k plain steps); the right
    // (top) segment consumes one slot as its entry and has q-1 free slots; the
    // left (bottom) segment reuses the original entry and keeps all q slots.
    struct OptDP {
        static std::vector<std::vector<long long>>& table() {
            static std::vector<std::vector<long long>> t;
            return t;
        }
        static long long cost(int n, int q) {
            if (n <= 1 || q <= 0) return n;
            auto& t = table();
            if ((int)t.size() <= n) t.resize(n + 1);
            if ((int)t[n].size() <= q) t[n].resize(q + 1, -1);
            if (t[n][q] >= 0) return t[n][q];
            long long best = std::numeric_limits<long long>::max();
            for (int k = 1; k < n; ++k)
                best = std::min(best, (long long)k + cost(n - k, q - 1) + cost(k, q));
            return t[n][q] = best;
        }
    };

    long long dpCost(int n, int q) { return OptDP::cost(n, q); }

    int bestSplit(int n, int q) {
        int bestK = 1;
        long long best = std::numeric_limits<long long>::max();
        for (int k = 1; k < n; ++k) {
            long long c = (long long)k + dpCost(n - k, q - 1) + dpCost(k, q);
            if (c < best) { best = c; bestK = k; }
        }
        return bestK;
    }

    void buildRec(int n, int q, int entrySlot, int lo, RevolvePlan& plan,
                  std::vector<char>& used,
                  const std::function<int()>& allocSlot,
                  const std::function<void(int)>& freeSlot) {
        if (n <= 1 || q <= 0) {
            plan.actions.push_back(RevAction::restore(entrySlot));
            plan.actions.push_back(RevAction::uturn(lo, lo + n));
            plan.uturnSteps += n;
            return;
        }
        int k = bestSplit(n, q);
        int split = lo + k;
        int splitSlot = allocSlot();

        // Rebuild the split-point state from the entry checkpoint (binomial
        // stride k), then snapshot it into the newly allocated slot.
        plan.actions.push_back(RevAction::restore(entrySlot));
        plan.actions.push_back(RevAction::forward(lo, split));
        plan.rebuildForwardSteps += k;
        plan.actions.push_back(RevAction::store(splitSlot, split));

        // Reverse the top/right segment first (its right boundary is the known
        // adjoint frontier), entry = split checkpoint, q-1 free slots.
        buildRec(n - k, q - 1, splitSlot, split, plan, used, allocSlot, freeSlot);
        plan.actions.push_back(RevAction::release(splitSlot));
        freeSlot(splitSlot);

        // Then reverse the bottom/left segment against the original entry.
        buildRec(k, q, entrySlot, lo, plan, used, allocSlot, freeSlot);
    }

    int L_, S_;
};

template <class StepFn, class TerminalFn>
struct ChainResult {
    std::vector<double> gradInitial;  // d y / d x_0  (length D)
    double y = 0.0;                   // scalar output value
    int dimension = 0;
    int peakSlots = 0;                // measured peak resident state copies
    long long baseForwardSteps = 0;
    long long uturnSteps = 0;
    long long rebuildForwardSteps = 0;
    long long recomputeSteps = 0;
    long long planOptimalRecompute = 0;
    long long overheadBound = 0;
    int binomialLevel = 0;
    std::vector<int> slotResidentTrace;  // resident count after each Store/Release
};

// Execute a Revolve plan for a chain x_{i+1} = step(i, x_i).  `StepFn` is a
// generic functor with
//   template<class B> std::vector<typename B::S>
//       operator()(const B& backend, int stepIndex,
//                  const std::vector<typename B::S>& state) const;
// and `TerminalFn` maps the final state to a scalar with the same backend.
// The same functor definition is used in plain double mode (base sweep and
// rebuilds) and in Tape recording mode (segment UTurns), so there is a single
// source of truth for the physics.
template <class StepFn, class TerminalFn>
ChainResult<StepFn, TerminalFn> runCheckpointedChain(const RevolvePlan& plan,
                                                     const std::vector<double>& x0,
                                                     const StepFn& step,
                                                     const TerminalFn& terminal) {
    using ScalarState = std::vector<double>;
    const int D = static_cast<int>(x0.size());
    if (D == 0) throw std::invalid_argument("runCheckpointedChain: empty state");

    ChainResult<StepFn, TerminalFn> result;
    result.dimension = D;
    result.baseForwardSteps = plan.L;
    result.planOptimalRecompute = plan.optimalRecompute;
    result.overheadBound = plan.overheadBound;
    result.binomialLevel = plan.binomialLevel;
    result.uturnSteps = 0;
    result.rebuildForwardSteps = 0;
    result.recomputeSteps = 0;

    std::vector<double> live = x0;
    int pos = 0;

    std::vector<ScalarState> slotState(plan.S);
    std::vector<int> slotPos(plan.S, -1);
    std::vector<char> slotUsed(plan.S, 0);
    int resident = 0;
    int peak = 0;

    auto storeSlot = [&](int s, int p) {
        if (s < 0 || s >= plan.S) throw std::runtime_error("checkpoint slot out of range");
        slotState[s] = live;  // complete state copy
        slotPos[s] = p;
        if (!slotUsed[s]) { slotUsed[s] = 1; ++resident; }
        peak = std::max(peak, resident);
        result.slotResidentTrace.push_back(resident);
    };
    auto releaseSlot = [&](int s) {
        if (s >= 0 && s < plan.S && slotUsed[s]) {
            slotUsed[s] = 0;
            --resident;
            slotState[s].clear();
            slotPos[s] = -1;
        }
        result.slotResidentTrace.push_back(resident);
    };
    auto restoreSlot = [&](int s) {
        if (s < 0 || s >= plan.S || !slotUsed[s])
            throw std::runtime_error("restore of unavailable checkpoint slot");
        live = slotState[s];
        pos = slotPos[s];
    };

    DoubleBackend doubleBackend;
    std::vector<double> seedAdj(D, 0.0);
    int seedPos = -1;
    bool terminalSeeded = false;
    bool baseSweepDone = false;

    auto computeTerminalSeed = [&]() {
        // Tape the terminal scalar g(x_L) on a small dedicated tape to obtain
        // the adjoint seed bar x_L = grad g(x_L).
        Tape terminalTape;
        TapeBackend recording(terminalTape);
        std::vector<Var> finalVars(D);
        for (int j = 0; j < D; ++j) finalVars[j] = terminalTape.input(live[j]);
        Var yVar = terminal(recording, finalVars);
        result.y = terminalTape.nodes[yVar.id].value;
        terminalTape.reverse(yVar);
        for (int j = 0; j < D; ++j) seedAdj[j] = terminalTape.nodes[finalVars[j].id].adj;
        seedPos = plan.L;
        terminalSeeded = true;
    };

    for (const RevAction& act : plan.actions) {
        switch (act.type) {
            case RevActionType::Store:
                if (pos != act.pos)
                    throw std::runtime_error("Store at inconsistent position");
                storeSlot(act.slot, act.pos);
                break;

            case RevActionType::Release:
                releaseSlot(act.slot);
                break;

            case RevActionType::Restore:
                restoreSlot(act.slot);
                break;

            case RevActionType::Forward: {
                if (pos != act.start)
                    throw std::runtime_error("Forward start inconsistent with live position");
                for (int i = act.start; i < act.end; ++i)
                    live = step(doubleBackend, i, live);
                pos = act.end;
                if (!baseSweepDone && act.start == 0 && act.end == plan.L) {
                    baseSweepDone = true;
                    computeTerminalSeed();  // live == state_L
                } else if (baseSweepDone) {
                    result.rebuildForwardSteps += act.end - act.start;
                }
                break;
            }

            case RevActionType::UTurn: {
                if (!terminalSeeded) throw std::runtime_error("UTurn before terminal seed");
                if (pos != act.start)
                    throw std::runtime_error("UTurn start inconsistent with live position");
                if (seedPos != act.end)
                    throw std::runtime_error("UTurn adjoint frontier mismatch");

                // Fresh segment tape: record steps [start,end) from the
                // restored state at `start`, then reverse with the known seed
                // at `end`.  The segment tape is destroyed after the reverse,
                // so only one segment's graph is resident at a time.
                Tape segmentTape;
                TapeBackend segmentBackend(segmentTape);
                std::vector<Var> segmentInput(D);
                for (int j = 0; j < D; ++j) segmentInput[j] = segmentTape.input(live[j]);
                std::vector<Var> stateVars = segmentInput;
                for (int i = act.start; i < act.end; ++i)
                    stateVars = step(segmentBackend, i, stateVars);

                segmentTape.reverseSeeded(stateVars, seedAdj);
                std::vector<double> adjAtStart(D);
                for (int j = 0; j < D; ++j)
                    adjAtStart[j] = segmentTape.nodes[segmentInput[j].id].adj;
                seedAdj = std::move(adjAtStart);
                seedPos = act.start;
                result.uturnSteps += act.end - act.start;
                break;
            }
        }
    }

    if (seedPos != 0) throw std::runtime_error("Revolve run did not reach position 0");
    result.peakSlots = peak;
    result.recomputeSteps = result.uturnSteps + result.rebuildForwardSteps;
    result.gradInitial = std::move(seedAdj);
    return result;
}

// Reference: one full Tape recording all L steps (no checkpointing) followed
// by a single reverse.  Used by tests as the exact gradient oracle.
template <class StepFn, class TerminalFn>
inline std::vector<double> fullTapeChainGradient(int L, const std::vector<double>& x0,
                                                 const StepFn& step,
                                                 const TerminalFn& terminal,
                                                 double* yOut = nullptr) {
    const int D = static_cast<int>(x0.size());
    Tape tape;
    TapeBackend backend(tape);
    std::vector<Var> inputs(D);
    for (int j = 0; j < D; ++j) inputs[j] = tape.input(x0[j]);
    std::vector<Var> state = inputs;
    for (int i = 0; i < L; ++i) state = step(backend, i, state);
    Var y = terminal(backend, state);
    if (yOut != nullptr) *yOut = tape.nodes[y.id].value;
    tape.reverse(y);
    return tape.grads(inputs);
}

}  // namespace adcore
