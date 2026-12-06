// Minimal embeddability example: a small cyclic object graph driven through
// the SATB barrier with a tiny incremental budget.

#include "gc/gc.hpp"

#include <cstdio>
#include <vector>

namespace {

struct Cell : gc::GcObject {
    int value = 0;
    Cell* next = nullptr;

    explicit Cell(int v) : value(v) {}

    void gcScan(gc::Scanner& scanner) override { scanner.visit(next); }
};

} // namespace

int main() {
    gc::GC gc;

    gc::Root<Cell> head(gc);
    Cell* a = gc.allocate<Cell>(1);
    Cell* b = gc.allocate<Cell>(2);
    gc.store(a->next, b);
    gc.store(b->next, a); // Arbitrary cycle.
    head = a;

    // Interleave tiny mark steps with barrier-protected mutations.
    gc.beginCycle();
    for (int i = 0; i < 64 && gc.phase() != gc::Phase::Idle; ++i) {
        gc.step(1);
        if (i == 2) {
            Cell* c = gc.allocate<Cell>(3); // Allocated mid-marking: gray.
            gc.store(b->next, c);            // SATB barrier preserves old `a`.
            gc.store(c->next, a);
        }
    }

    std::printf("live objects=%zu (expect 3), cycles=%llu, weak clears=%llu\n",
                gc.liveObjectCount(),
                static_cast<unsigned long long>(gc.stats().cyclesCompleted),
                static_cast<unsigned long long>(gc.stats().weakCleared));

    // Drop the root: the whole cycle is now unreachable. A quiescent cycle
    // marks nothing from roots and sweeps the cycle; the second collect is a
    // no-op that proves the heap is empty and balanced.
    head.reset();
    gc.collect();
    std::size_t afterFirst = gc.liveObjectCount();
    gc.collect();
    std::size_t afterSecond = gc.liveObjectCount();

    std::printf("after dropping root: cycle1 live=%zu, cycle2 live=%zu\n",
                afterFirst, afterSecond);
    return afterSecond == 0 ? 0 : 1;
}
