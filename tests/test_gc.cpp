// test_gc.cpp - Correctness and stress tests for the SATB tri-color GC.
//
// The suite deliberately interleaves tiny-budget incremental steps with a
// high-frequency random mutator that rewrites pointer graphs, builds cyclic
// garbage, and exercises weak references / WeakMap invalidation. A STW DFS
// cross-validator asserts zero soundness bugs and eventual reclamation of
// all unreachable cyclic garbage.

#include "gc/gc.hpp"
#include "gc/validator.hpp"

#include <array>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <memory>
#include <random>
#include <string>
#include <vector>

namespace {

int g_checks = 0;
int g_failures = 0;

#define CHECK(cond)                                                                  \
    do {                                                                             \
        ++g_checks;                                                                  \
        if (!(cond)) {                                                               \
            ++g_failures;                                                            \
            std::cerr << "  CHECK failed: " #cond " [" __FILE__ ":" << __LINE__     \
                      << "]\n";                                                      \
        }                                                                            \
    } while (0)

#define CHECK_EQ(a, b)                                                               \
    do {                                                                             \
        ++g_checks;                                                                  \
        auto check_va = (a);                                                         \
        auto check_vb = (b);                                                         \
        if (!(check_va == check_vb)) {                                               \
            ++g_failures;                                                            \
            std::cerr << "  CHECK_EQ failed: " #a " == " #b " (value="               \
                      << check_va << " vs " << check_vb << ") [" __FILE__ << ":"     \
                      << __LINE__ << "]\n";                                          \
        }                                                                            \
    } while (0)

void printReportErrors(const gc::testing::ValidationReport& report,
                       const char* what) {
    if (!report.ok) {
        std::cerr << "  cross-validator failures during " << what << ":\n";
        for (const std::string& message : report.errors) {
            std::cerr << "    - " << message << "\n";
        }
    }
}

#define CHECK_REPORT(report, what)                                                   \
    do {                                                                             \
        auto check_report = (report);                                                \
        printReportErrors(check_report, what);                                       \
        CHECK(check_report.ok);                                                      \
    } while (0)

// Managed graph node with two named strong fields and a fixed fan-out array.
// All pointer mutations go through GC::store so the SATB barrier sees them.
struct Node : gc::GcObject {
    int id = 0;
    Node* a = nullptr;
    Node* b = nullptr;
    std::array<Node*, 6> kids{};
    int kidCount = 0;

    explicit Node(int nodeId) : id(nodeId) {}

    void gcScan(gc::Scanner& scanner) override {
        scanner.visit(a);
        scanner.visit(b);
        for (int i = 0; i < kidCount; ++i) {
            scanner.visit(kids[static_cast<std::size_t>(i)]);
        }
    }
};

// ---------------------------------------------------------------------------
// 1. Basic mark-sweep over a rooted cyclic graph.
// ---------------------------------------------------------------------------
void test_basic_cycle() {
    std::cout << "[1] basic rooted cycle + full collect\n";
    gc::GC gc;
    gc::Root<Node> root(gc);

    Node* a = gc.allocate<Node>(1);
    Node* b = gc.allocate<Node>(2);
    Node* c = gc.allocate<Node>(3);
    gc.store(a->a, b);
    gc.store(b->a, c);
    gc.store(c->a, a); // Strong cycle.
    root = a;

    CHECK_EQ(gc.liveObjectCount(), static_cast<std::size_t>(3));
    gc.collect();
    CHECK_EQ(gc.liveObjectCount(), static_cast<std::size_t>(3));
    CHECK(gc.contains(a) && gc.contains(b) && gc.contains(c));

    gc::testing::CrossValidator validator(gc);
    gc::testing::ValidationReport report = validator.checkSoundness();
    CHECK_REPORT(report, "basic cycle after collect");
    CHECK_EQ(report.reachableCount, static_cast<std::size_t>(3));
    CHECK_EQ(report.extraCount, static_cast<std::size_t>(0));

    root.reset();
    gc.collect();
    CHECK_EQ(gc.liveObjectCount(), static_cast<std::size_t>(0));
    CHECK_EQ(gc.stats().objectsFreed, 3ULL);
    CHECK_EQ(gc.stats().bytesAllocated - gc.stats().bytesFreed,
             static_cast<std::uint64_t>(gc.liveBytes()));
}

// ---------------------------------------------------------------------------
// 2. SATB barrier deterministically preserves the overwritten old pointer
//    (snapshot object survives this cycle as floating garbage and is reclaimed
//    on the next quiescent cycle). A control run with the SATB old-record
//    disabled proves the barrier is the retaining mechanism.
// ---------------------------------------------------------------------------
void test_satb_old_pointer() {
    std::cout << "[2] SATB old-pointer preservation / floating garbage\n";

    auto buildScenario = [](bool satbEnabled) {
        gc::GC gc;
        gc.setClosureMarkNew(true);
        gc.setSatbEnabled(satbEnabled);

        gc::Root<Node> root(gc);
        Node* r = gc.allocate<Node>(10);
        Node* p = gc.allocate<Node>(11);
        Node* oldTarget = gc.allocate<Node>(12);
        Node* newTarget = gc.allocate<Node>(13);
        gc.store(r->a, p);
        gc.store(p->a, oldTarget); // Snapshot edge p -> oldTarget.
        root = r;

        gc::WeakRef<Node> oldWeak(gc, oldTarget);
        gc::WeakRef<Node> newWeak(gc, newTarget);

        gc.beginCycle();
        gc.step(1); // MARK_ROOTS: r becomes gray.
        gc.step(1); // Scan r: p becomes gray (p not scanned yet).

        // Mutator rewrites the edge of the still-gray p before the marker
        // scans it. The SATB barrier must record oldTarget.
        gc.store(p->a, newTarget);
        CHECK(gc.stats().barrierCalls >= 1);
        if (satbEnabled) {
            CHECK(gc.stats().satbOldRecords >= 1);
        }

        gc::testing::CrossValidator validator(gc);
        int steps = 0;
        while (gc.phase() != gc::Phase::Idle && steps < 10000) {
            gc.step(1);
            gc::testing::ValidationReport colors =
                validator.checkTriColorInvariant();
            CHECK_REPORT(colors, "SATB scenario mid-cycle");
            ++steps;
        }
        CHECK(gc.phase() == gc::Phase::Idle);

        gc::testing::ValidationReport sound = validator.checkSoundness();
        CHECK_REPORT(sound, "SATB scenario cycle end");

        if (satbEnabled) {
            // Snapshot old target is kept alive by SATB this cycle...
            CHECK(gc.contains(oldTarget));
            CHECK(oldWeak.get() != nullptr);
            CHECK(gc.contains(r) && gc.contains(p) && gc.contains(newTarget));
            // ...and with no strong path left it is reclaimed next cycle.
            gc.collect();
            CHECK(!gc.contains(oldTarget));
            CHECK(oldWeak.get() == nullptr);
            CHECK(newWeak.get() != nullptr);
        } else {
            // Control: without the SATB old record the snapshot-only object
            // is collected in the very first cycle (current graph is sound).
            CHECK(!gc.contains(oldTarget));
            CHECK(oldWeak.get() == nullptr);
            CHECK(gc.contains(r) && gc.contains(p) && gc.contains(newTarget));
        }
    };

    buildScenario(true);
    buildScenario(false);
}

// ---------------------------------------------------------------------------
// 3. WeakRef semantics: rooted referents survive; unreachable cyclic garbage
//    is auto-nulled and freed.
// ---------------------------------------------------------------------------
void test_weak_refs() {
    std::cout << "[3] WeakRef auto-null on death\n";
    gc::GC gc;
    gc::Root<Node> kept(gc);

    Node* alive = gc.allocate<Node>(20);
    kept = alive;
    gc::WeakRef<Node> aliveWeak(gc, alive);

    Node* g1 = gc.allocate<Node>(21);
    Node* g2 = gc.allocate<Node>(22);
    gc.store(g1->a, g2);
    gc.store(g2->a, g1); // Unrooted cycle.
    gc::WeakRef<Node> garbageWeak1(gc, g1);
    gc::WeakRef<Node> garbageWeak2(gc, g2);

    gc.collect();
    CHECK(aliveWeak.get() == alive);
    CHECK(garbageWeak1.get() == nullptr);
    CHECK(garbageWeak2.get() == nullptr);
    CHECK(!gc.contains(g1) && !gc.contains(g2));
    CHECK(gc.contains(alive));
    CHECK_EQ(gc.stats().weakCleared, 2ULL);

    // WeakRef reset/rebind works.
    gc::WeakRef<Node> rebound(gc, alive);
    CHECK(rebound.get() == alive);
    Node* other = gc.allocate<Node>(23);
    gc::Root<Node> otherRoot(gc, other); // A WeakRef alone does not keep alive.
    rebound.reset(other);
    CHECK(rebound.get() == other);
    gc.collect();
    CHECK(rebound.get() == other);
    CHECK(otherRoot.get() == other);
}

// ---------------------------------------------------------------------------
// 4. WeakMap: alive keys retain strong values; dead keys are pruned and their
//    values become collectible.
// ---------------------------------------------------------------------------
void test_weak_map() {
    std::cout << "[4] WeakMap weak-key / strong-value semantics\n";
    gc::GC gc;
    gc::WeakMap<Node, Node> map(gc);

    Node* key = gc.allocate<Node>(30);
    Node* value = gc.allocate<Node>(31);
    gc::Root<Node> keyRoot(gc, key);
    map.put(key, value);

    gc.collect();
    map.prune();
    CHECK_EQ(map.size(), static_cast<std::size_t>(1));
    CHECK(map.get(key) == value);
    CHECK(gc.contains(value));

    // Overwrite with a new value.
    Node* value2 = gc.allocate<Node>(32);
    map.put(key, value2);
    gc.collect();
    map.prune();
    CHECK(map.get(key) == value2);

    // Drop the strong key root; the key is only weakly held by the map.
    keyRoot.reset();
    gc.collect();
    map.prune();
    CHECK_EQ(map.size(), static_cast<std::size_t>(0));
    CHECK(map.get(key) == nullptr);

    // The map's strong value root was unregistered by prune(); the value is
    // now unreachable and gets reclaimed on the next cycle.
    gc.collect();
    CHECK(!gc.contains(value2));
}

// ---------------------------------------------------------------------------
// 5. Allocations during SWEEP are colored black and are never mis-freed by
//    the in-flight sweep cursor; they remain reachable via the mutator.
// ---------------------------------------------------------------------------
void test_sweep_allocation_protocol() {
    std::cout << "[5] sweep-phase allocation anti-misdelete protocol\n";
    gc::GC gc;
    gc::Root<Node> root(gc);
    Node* anchor = gc.allocate<Node>(40);
    root = anchor;

    Node* dead1 = gc.allocate<Node>(41);
    Node* dead2 = gc.allocate<Node>(42);
    gc.store(dead1->a, dead2);
    gc.store(dead2->a, dead1);
    gc::WeakRef<Node> deadWeak1(gc, dead1);
    gc::WeakRef<Node> deadWeak2(gc, dead2);

    gc.beginCycle();
    gc::testing::CrossValidator validator(gc);

    int guard = 0;
    while (gc.phase() != gc::Phase::SweepIncremental &&
           gc.phase() != gc::Phase::Idle && guard < 100000) {
        gc.step(1);
        ++guard;
    }
    CHECK(gc.phase() == gc::Phase::SweepIncremental);

    // Allocate while the sweep cursor is still walking the heap.
    Node* late = gc.allocate<Node>(43);
    CHECK(late->gcColor() == gc::Color::Black);
    gc.store(anchor->a, late); // Barrier inactive during sweep: plain store.

    while (gc.phase() != gc::Phase::Idle && guard < 200000) {
        gc.step(1);
        ++guard;
        gc::testing::ValidationReport colors =
            validator.checkTriColorInvariant();
        CHECK_REPORT(colors, "sweep protocol colors");
    }
    CHECK(gc.phase() == gc::Phase::Idle);

    CHECK(gc.contains(anchor) && gc.contains(late));
    CHECK(!gc.contains(dead1) && !gc.contains(dead2));
    CHECK(deadWeak1.get() == nullptr && deadWeak2.get() == nullptr);

    gc::testing::ValidationReport sound = validator.checkSoundness();
    CHECK_REPORT(sound, "sweep protocol soundness");
    CHECK_EQ(sound.reachableCount, static_cast<std::size_t>(2));
    CHECK_EQ(gc.liveObjectCount(), static_cast<std::size_t>(2));

    // Another quiescent cycle keeps the rooted late object.
    gc.collect();
    CHECK(gc.contains(late));
    CHECK_EQ(gc.liveObjectCount(), static_cast<std::size_t>(2));
}

// ---------------------------------------------------------------------------
// 6. Large deterministic graph through full cycles + validator.
// ---------------------------------------------------------------------------
void test_large_graph() {
    std::cout << "[6] large random-ish graph full cycles\n";
    gc::GC gc;
    const std::size_t nodeCount = 1200;
    std::vector<gc::WeakRef<Node>> pool;
    pool.reserve(nodeCount);
    std::vector<Node*> nodes;
    nodes.reserve(nodeCount);

    gc::Root<Node> root(gc);
    std::mt19937_64 rng(0xABCDEF1234ULL);
    for (std::size_t i = 0; i < nodeCount; ++i) {
        Node* node = gc.allocate<Node>(static_cast<int>(i));
        nodes.push_back(node);
        pool.emplace_back(gc, node);
    }
    root = nodes[0];
    for (std::size_t i = 0; i < nodeCount; ++i) {
        // Deterministic ring on field `a` guarantees every node is reachable
        // from nodes[0] and forms a large cycle.
        gc.store(nodes[i]->a, nodes[(i + 1) % nodeCount]);
        Node* targetB = nodes[static_cast<std::size_t>(rng() % nodeCount)];
        gc.store(nodes[i]->b, targetB);
        if (rng() % 2 == 0) {
            Node* kid = nodes[static_cast<std::size_t>(rng() % nodeCount)];
            gc.store(nodes[i]->kids[0], kid);
            nodes[i]->kidCount = 1;
        }
    }

    for (int cycle = 0; cycle < 3; ++cycle) {
        gc.collect();
        gc::testing::ValidationReport report =
            gc::testing::CrossValidator(gc).checkSoundness();
        CHECK_REPORT(report, "large graph cycle");
        CHECK_EQ(report.missingCount, static_cast<std::size_t>(0));
    }
    CHECK_EQ(gc.liveObjectCount(), nodeCount);
}

// ---------------------------------------------------------------------------
// 7. High-frequency randomized mutator vs tiny-budget incremental marking.
// ---------------------------------------------------------------------------
struct StressWorld {
    gc::GC gc;
    std::vector<gc::WeakRef<Node>> pool;
    std::vector<std::unique_ptr<gc::Root<Node>>> roots;
    gc::WeakMap<Node, Node> map;
    std::mt19937_64 rng;
    int nextId = 1;
    std::size_t nodeCap = 128;

    explicit StressWorld(std::uint64_t seed, std::size_t rootCount)
        : map(gc), rng(seed) {
        for (std::size_t i = 0; i < rootCount; ++i) {
            roots.push_back(std::make_unique<gc::Root<Node>>(gc));
        }
    }

    Node* makeNode() {
        Node* node = gc.allocate<Node>(nextId++);
        pool.emplace_back(gc, node);
        return node;
    }

    // Allocation during the stress is capped so one cycle's work stays bounded
    // and small step budgets always make progress to completion.
    Node* tryMakeNode() {
        if (pool.size() >= nodeCap) {
            return nullptr;
        }
        return makeNode();
    }

    // Acquire a live node from the weak pool, scanning from a random offset;
    // dead WeakRef entries (target auto-cleared) are skipped.
    Node* pickPool() {
        if (pool.empty()) {
            return nullptr;
        }
        const std::size_t count = pool.size();
        std::size_t start = static_cast<std::size_t>(rng() % count);
        for (std::size_t offset = 0; offset < count; ++offset) {
            Node* node = pool[(start + offset) % count].get();
            if (node != nullptr) {
                return node;
            }
        }
        return nullptr;
    }

    void seedGraph(std::size_t initialNodes) {
        nodeCap = initialNodes + 40;
        std::vector<Node*> initial;
        initial.reserve(initialNodes);
        for (std::size_t i = 0; i < initialNodes; ++i) {
            initial.push_back(makeNode());
        }
        for (std::size_t i = 0; i < initialNodes; ++i) {
            Node* src = initial[i];
            gc.store(src->a, initial[(i + 1) % initialNodes]);
            gc.store(src->b, initial[(i + 3) % initialNodes]);
            if (i % 2 == 0) {
                gc.store(src->kids[0], initial[(i + 2) % initialNodes]);
                src->kidCount = 1;
            }
        }
        for (const auto& root : roots) {
            *root = initial[static_cast<std::size_t>(rng() % initial.size())];
        }
        // Seed a WeakMap with a handful of live key/value pairs.
        for (std::size_t i = 0; i < 10; ++i) {
            Node* key = initial[static_cast<std::size_t>(rng() % initial.size())];
            Node* value = makeNode();
            map.put(key, value);
        }
    }

    // One high-frequency mutator action. Every pointer write uses the barrier
    // or a barrier-protected root handle.
    void mutate() {
        Node* src = pickPool();
        if (src == nullptr) {
            return;
        }
        const unsigned kind = static_cast<unsigned>(rng() % 12U);

        switch (kind) {
        case 0: // rewrite field a
            gc.store(src->a, pickPool());
            break;
        case 1: // rewrite field b
            gc.store(src->b, pickPool());
            break;
        case 2: // clear field a
            gc.store(src->a, static_cast<Node*>(nullptr));
            break;
        case 3: // grow a fixed kid slot
            if (src->kidCount < static_cast<int>(src->kids.size())) {
                Node* target = (rng() % 4 == 0) ? tryMakeNode() : pickPool();
                if (target == nullptr) {
                    target = pickPool();
                }
                gc.store(src->kids[static_cast<std::size_t>(src->kidCount)],
                         target);
                ++src->kidCount;
            } else {
                gc.store(src->a, pickPool());
            }
            break;
        case 4: // rewrite an existing kid slot
            if (src->kidCount > 0) {
                int slot = static_cast<int>(rng() %
                                            static_cast<unsigned>(src->kidCount));
                gc.store(src->kids[static_cast<std::size_t>(slot)],
                         pickPool());
            }
            break;
        case 5: // null out a kid slot
            if (src->kidCount > 0) {
                int slot = static_cast<int>(rng() %
                                            static_cast<unsigned>(src->kidCount));
                gc.store(src->kids[static_cast<std::size_t>(slot)],
                         static_cast<Node*>(nullptr));
            }
            break;
        case 6: // repoint a strong root
            *roots[static_cast<std::size_t>(rng() % roots.size())] =
                pickPool();
            break;
        case 7: // allocate a node and attach it into the graph
            {
                Node* fresh = tryMakeNode();
                if (fresh != nullptr) {
                    gc.store(fresh->a, pickPool());
                    gc.store(src->a, fresh);
                } else {
                    gc.store(src->a, pickPool());
                }
            }
            break;
        case 8: // build a fresh unreachable cyclic garbage cluster
            {
                if (pool.size() + 3 <= nodeCap) {
                    Node* g1 = makeNode();
                    Node* g2 = makeNode();
                    Node* g3 = makeNode();
                    gc.store(g1->a, g2);
                    gc.store(g2->a, g3);
                    gc.store(g3->a, g1);
                } else {
                    gc.store(src->b, pickPool());
                }
            }
            break;
        case 9: // WeakMap churn: put a fresh value for a random live key
            {
                Node* key = pickPool();
                if (key != nullptr && map.size() < 16U) {
                    Node* value = (rng() % 4 == 0) ? tryMakeNode()
                                                   : pickPool();
                    if (value != nullptr) {
                        map.put(key, value);
                    }
                } else if (key != nullptr) {
                    (void)map.get(key);
                }
            }
            break;
        case 10: // WeakMap prune-equivalent lookup churn
            {
                Node* key = pickPool();
                if (key != nullptr) {
                    (void)map.get(key);
                }
            }
            break;
        default: // combine: rewrite both fields
            gc.store(src->a, pickPool());
            gc.store(src->b, pickPool());
            break;
        }
    }
};

void runStress(std::uint64_t seed, int rounds, std::size_t initialNodes,
               const char* label) {
    std::cout << "[8] random stress '" << label << "' seed=" << seed
              << " rounds=" << rounds << " initial=" << initialNodes << "\n";

    StressWorld world(seed, 6);
    world.seedGraph(initialNodes);

    gc::testing::CrossValidator validator(world.gc);
    std::size_t peakLive = 0;
    const bool debug = std::getenv("GC_STRESS_DEBUG") != nullptr;

    for (int round = 0; round < rounds; ++round) {
        world.gc.beginCycle();
        int steps = 0;
        while (world.gc.phase() != gc::Phase::Idle) {
            const std::size_t budget =
                1 + static_cast<std::size_t>(world.rng() % 3U); // 1..3 items
            const bool finished = world.gc.step(budget);
            ++steps;

            if (debug && (steps % 256 == 0)) {
                std::cerr << "    dbg round=" << round << " step=" << steps
                          << " phase=" << static_cast<int>(world.gc.phase())
                          << " live=" << world.gc.liveObjectCount()
                          << " pool=" << world.pool.size()
                          << " gray=" << world.gc.grayWorklist().size()
                          << " roots=" << world.gc.rootSlotCount() << "\n";
            }

            if (finished) {
                break;
            }

            const unsigned burst =
                1 + static_cast<unsigned>(world.rng() % 3U); // 1..3 actions
            for (unsigned action = 0; action < burst; ++action) {
                world.mutate();
            }

            gc::testing::ValidationReport colors =
                validator.checkTriColorInvariant();
            if (!colors.ok) {
                std::cerr << "  color invariant violation at round " << round
                          << " step " << steps << "\n";
                printReportErrors(colors, "stress tri-color");
                CHECK(false);
                return;
            }
            CHECK(colors.ok);

            if (steps > 200000) {
                std::cerr << "  step guard exceeded (state machine stuck)\n";
                CHECK(false);
                return;
            }
        }

        world.map.prune();
        gc::testing::ValidationReport sound = validator.checkSoundness();
        if (!sound.ok) {
            std::cerr << "  soundness violation at round " << round << "\n";
            printReportErrors(sound, "stress soundness");
            CHECK(false);
            return;
        }
        CHECK(sound.ok);
        peakLive = std::max(peakLive, world.gc.liveObjectCount());

        if ((round + 1) % 5 == 0) {
            std::cout << "    round " << (round + 1)
                      << ": live=" << world.gc.liveObjectCount()
                      << " heap=" << sound.heapCount
                      << " reachable=" << sound.reachableCount
                      << " extra(floating)=" << sound.extraCount
                      << " freed=" << world.gc.stats().objectsFreed << "\n";
        }
    }

    // Quiescent drain: two mutation-free cycles with WeakMap pruning between
    // them. All unreachable cyclic garbage and floating garbage must be gone.
    world.map.prune();
    world.gc.collect();
    world.map.prune();
    world.gc.collect();

    gc::testing::ValidationReport finalReport = validator.checkAll();
    CHECK_REPORT(finalReport, "stress final quiescent drain");
    CHECK_EQ(finalReport.missingCount, static_cast<std::size_t>(0));
    CHECK_EQ(finalReport.danglingEdges, static_cast<std::size_t>(0));
    CHECK_EQ(finalReport.blackToWhiteEdges, static_cast<std::size_t>(0));
    CHECK_EQ(finalReport.reachableCount, finalReport.heapCount);
    CHECK_EQ(world.gc.liveObjectCount(), finalReport.heapCount);

    std::size_t weakAlive = 0;
    for (const auto& weak : world.pool) {
        if (weak.get() != nullptr) {
            ++weakAlive;
        }
    }
    CHECK_EQ(weakAlive, world.gc.liveObjectCount());

    // Allocation/free accounting must balance (no leak / no double free).
    CHECK_EQ(world.gc.stats().objectsAllocated - world.gc.stats().objectsFreed,
             world.gc.liveObjectCount());
    CHECK_EQ(world.gc.stats().bytesAllocated - world.gc.stats().bytesFreed,
             world.gc.liveBytes());

    std::cout << "    final live=" << world.gc.liveObjectCount()
              << " peak=" << peakLive
              << " allocated=" << world.gc.stats().objectsAllocated
              << " freed=" << world.gc.stats().objectsFreed
              << " barrierCalls=" << world.gc.stats().barrierCalls
              << " satbOld=" << world.gc.stats().satbOldRecords
              << " weakCleared=" << world.gc.stats().weakCleared << "\n";
}

// ---------------------------------------------------------------------------
// 8. Random cyclic garbage clusters created under tiny-budget interleaving
//    must all be reclaimed within two cycles; the rooted core stays intact.
// ---------------------------------------------------------------------------
void test_cyclic_garbage_fuzz() {
    std::cout << "[7] randomized cyclic garbage reclaim under interleaving\n";
    gc::GC gc;
    gc::Root<Node> coreRoot(gc);
    std::mt19937_64 rng(0x71A5EEDULL);

    const std::size_t coreSize = 24;
    std::vector<Node*> core;
    core.reserve(coreSize);
    for (std::size_t i = 0; i < coreSize; ++i) {
        core.push_back(gc.allocate<Node>(500 + static_cast<int>(i)));
    }
    // Immutable ring on field `a` keeps every core node strongly reachable.
    for (std::size_t i = 0; i < coreSize; ++i) {
        gc.store(core[i]->a, core[(i + 1) % coreSize]);
    }
    coreRoot = core[0];

    std::vector<gc::WeakRef<Node>> clusterWatch;
    gc::testing::CrossValidator validator(gc);

    for (int round = 0; round < 40; ++round) {
        const unsigned clusters = 1 + static_cast<unsigned>(rng() % 3U);
        for (unsigned c = 0; c < clusters; ++c) {
            const std::size_t len = 2 + static_cast<std::size_t>(rng() % 3U);
            Node* first = gc.allocate<Node>(900 + round * 10 +
                                            static_cast<int>(c));
            Node* previous = first;
            for (std::size_t i = 1; i < len; ++i) {
                Node* next = gc.allocate<Node>(1000 + round * 10 +
                                              static_cast<int>(c) * 4 +
                                              static_cast<int>(i));
                gc.store(previous->a, next);
                previous = next;
            }
            gc.store(previous->a, first); // Closed cycle, no root edge.
            clusterWatch.emplace_back(gc, first);
        }

        gc.beginCycle();
        int steps = 0;
        while (gc.phase() != gc::Phase::Idle) {
            gc.step(1 + static_cast<std::size_t>(rng() % 3U));
            ++steps;

            // Mutator rewrites the mutable `b`/kid edges of the rooted core.
            Node* src = core[static_cast<std::size_t>(rng() % coreSize)];
            Node* target =
                core[static_cast<std::size_t>(rng() % coreSize)];
            if (rng() % 2 == 0) {
                gc.store(src->b, target);
            } else {
                const int slot = static_cast<int>(rng() % src->kids.size());
                gc.store(src->kids[static_cast<std::size_t>(slot)], target);
                src->kidCount = static_cast<int>(src->kids.size());
            }

            gc::testing::ValidationReport colors =
                validator.checkTriColorInvariant();
            CHECK_REPORT(colors, "cyclic garbage fuzz colors");
            if (steps > 50000) {
                CHECK(false);
                return;
            }
        }

        // One quiescent cycle drains any SATB/allocation floating garbage.
        gc.collect();

        for (const auto& watch : clusterWatch) {
            CHECK(watch.get() == nullptr);
        }

        gc::testing::ValidationReport sound = validator.checkSoundness();
        CHECK_REPORT(sound, "cyclic garbage fuzz soundness");
        CHECK_EQ(sound.missingCount, static_cast<std::size_t>(0));
        CHECK_EQ(gc.liveObjectCount(), coreSize);
        CHECK_EQ(sound.reachableCount, coreSize);
    }

    std::cout << "    cluster cycles watched=" << clusterWatch.size()
              << " all reclaimed; core live=" << gc.liveObjectCount() << "\n";
}

std::uint64_t envSeed(const char* name, std::uint64_t fallback) {
    const char* value = std::getenv(name);
    if (value == nullptr || *value == '\0') {
        return fallback;
    }
    return static_cast<std::uint64_t>(std::strtoull(value, nullptr, 10));
}

} // namespace

int main(int argc, char** argv) {
    bool quick = false;
    for (int i = 1; i < argc; ++i) {
        if (std::string(argv[i]) == "--quick") {
            quick = true;
        }
    }

    std::cout << "gc_tests: C++17 SATB tri-color incremental GC\n";

    test_basic_cycle();
    test_satb_old_pointer();
    test_weak_refs();
    test_weak_map();
    test_sweep_allocation_protocol();
    test_large_graph();

    test_cyclic_garbage_fuzz();

    const std::uint64_t seedA = envSeed("GC_STRESS_SEED_A", 0xC0FFEE1234ULL);
    const std::uint64_t seedB = envSeed("GC_STRESS_SEED_B", 0xDEADBEEF5678ULL);
    if (quick) {
        runStress(seedA, 6, 40, "quick");
    } else {
        runStress(seedA, 24, 96, "dense");
        runStress(seedB, 10, 48, "sparse");
    }

    std::cout << "\n========================================\n";
    std::cout << "total checks=" << g_checks << " failures=" << g_failures
              << "\n";
    std::cout << (g_failures == 0 ? "ALL TESTS PASSED\n"
                                   : "TESTS FAILED\n");
    return g_failures == 0 ? 0 : 1;
}
