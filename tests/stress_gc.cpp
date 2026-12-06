// Deterministic randomized stress test for the generational Cheney GC.
//
// A fixed bidirectional-ish ring of persistent nodes is reachable from four
// old container roots (the ring's `a` links are never rewritten, so the whole
// skeleton stays reachable).  Each round: allocate fresh young leaves, walk
// the current graph, randomly rewrite `b` slots through the write barrier
// (targets: ring nodes, fresh young leaves, or null), allocate garbage, then
// run Minor or Major GC.  Every round verifies pointer liveness, ring topology
// and the exact old->young edge == remembered-set size invariant.

#include "cheney_gc.hpp"

#include <cstdint>
#include <iostream>
#include <random>
#include <unordered_map>
#include <unordered_set>
#include <vector>

using namespace cheney_gc;

namespace {

int g_checks = 0;
int g_failures = 0;

#define CHECK(cond)                                                                    \
    do {                                                                               \
        ++g_checks;                                                                    \
        if (!(cond)) {                                                                 \
            ++g_failures;                                                              \
            std::cerr << "[STRESS-FAIL] " << __FILE__ << ':' << __LINE__                \
                      << " CHECK(" #cond ")\n";                                        \
        }                                                                              \
    } while (0)

#define CHECK_EQ(a, b)                                                                 \
    do {                                                                               \
        auto stress_actual = (a);                                                      \
        auto stress_expected = (b);                                                    \
        ++g_checks;                                                                    \
        if (!(stress_actual == stress_expected)) {                                      \
            ++g_failures;                                                              \
            std::cerr << "[STRESS-FAIL] " << __FILE__ << ':' << __LINE__                \
                      << " CHECK_EQ(" #a ", " #b ") got " << stress_actual             \
                      << " expected " << stress_expected << '\n';                       \
        }                                                                              \
    } while (0)

struct Node {
    GcHeader gc;
    Node* a; // fixed ring-next link for skeleton nodes
    Node* b; // random mutable edge
    int id;
};

void scanNode(void* object, SlotVisitor& visitor) {
    Node* node = static_cast<Node*>(object);
    visitor.visit(reinterpret_cast<Word*>(&node->a));
    visitor.visit(reinterpret_cast<Word*>(&node->b));
}

Node* makeNode(GcHeap& heap, int id, bool old_gen) {
    Node* node = old_gen ? heap.allocateOld<Node>(1u)
                         : heap.allocate<Node>(1u);
    node->a = nullptr;
    node->b = nullptr;
    node->id = id;
    return node;
}

struct Walk {
    std::unordered_map<int, Node*> by_id;
    std::size_t cross_edges = 0;
};

Walk walkGraph(GcHeap& heap, const std::vector<Node*>& roots) {
    Walk result;
    std::unordered_set<Node*> visited;
    std::vector<Node*> stack;
    for (Node* root : roots) {
        if (root != nullptr) {
            stack.push_back(root);
        }
    }
    while (!stack.empty()) {
        Node* node = stack.back();
        stack.pop_back();
        if (node == nullptr || !visited.insert(node).second) {
            continue;
        }
        result.by_id.emplace(node->id, node);
        CHECK(heap.isLiveAddress(node));
        CHECK_EQ(node->gc.magic, kHeaderMagic);
        Node* slots[2] = {node->a, node->b};
        for (Node* child : slots) {
            if (child == nullptr) {
                continue;
            }
            CHECK(heap.isLiveAddress(child));
            if (heap.isOld(node) && heap.isYoung(child)) {
                ++result.cross_edges;
            }
            stack.push_back(child);
        }
    }
    return result;
}

void checkRing(GcHeap& heap, const Walk& walk, int ring_size) {
    for (int i = 0; i < ring_size; ++i) {
        Node* node = walk.by_id.at(i);
        Node* next = walk.by_id.at((i + 1) % ring_size);
        CHECK(node->a == next); // ring link updated to current addresses
        CHECK(heap.isLiveAddress(node->a));
    }
}

} // namespace

int main() {
    constexpr int kContainerCount = 4;
    constexpr int kRingSize = 48;
    constexpr int kLeavesPerRound = 4;
    constexpr int kRounds = 240;

    Config config;
    config.young_semispace_bytes = 256u * 1024u;
    config.old_bytes = 256u * 1024u;
    config.tenuring_threshold = 2;
    GcHeap heap(config, &scanNode);

    // Old container roots, each a registered root slot.
    std::vector<Node*> containers;
    containers.reserve(kContainerCount);
    for (int i = 0; i < kContainerCount; ++i) {
        Node* container = makeNode(heap, 1000 + i, /*old_gen=*/true);
        containers.push_back(container);
        heap.addRoot(containers[i]);
    }

    // Persistent ring skeleton, initially young and linked directly.
    std::vector<Node*> ring;
    ring.reserve(kRingSize);
    for (int i = 0; i < kRingSize; ++i) {
        ring.push_back(makeNode(heap, i, /*old_gen=*/false));
    }
    for (int i = 0; i < kRingSize; ++i) {
        ring[i]->a = ring[(i + 1) % kRingSize];
    }
    // Each container barrier-links one ring anchor (old -> young cross roots).
    for (int c = 0; c < kContainerCount; ++c) {
        const int anchor = c * (kRingSize / kContainerCount);
        heap.writeField(containers[c], containers[c]->a, ring[anchor]);
    }

    std::mt19937 rng(0xC0FFEEu);
    std::uniform_int_distribution<int> ring_dist(0, kRingSize - 1);
    std::uniform_int_distribution<int> owner_dist(0, kRingSize +
                                                     kContainerCount - 1);
    std::uniform_int_distribution<int> choice_dist(0, 99);

    int next_leaf_id = 2000;
    for (int round = 0; round < kRounds; ++round) {
        // Fresh young leaves (no collection is triggered by these small bumps).
        std::vector<Node*> leaves;
        leaves.reserve(kLeavesPerRound);
        for (int i = 0; i < kLeavesPerRound; ++i) {
            leaves.push_back(
                makeNode(heap, next_leaf_id++, /*old_gen=*/false));
        }

        Walk current = walkGraph(heap, containers);
        CHECK_EQ(current.by_id.count(0), 1u);
        CHECK_EQ(current.by_id.count(kRingSize - 1), 1u);
        checkRing(heap, current, kRingSize);

        // Random mutable `b` rewrites through the barrier.
        for (int mutation = 0; mutation < 12; ++mutation) {
            const int owner_index = owner_dist(rng);
            Node* owner = (owner_index < kRingSize)
                              ? current.by_id.at(owner_index)
                              : current.by_id.at(1000 + (owner_index -
                                                           kRingSize));
            const int choice = choice_dist(rng);
            Node* target = nullptr;
            if (choice < 40) {
                target = current.by_id.at(ring_dist(rng)); // ring node
            } else if (choice < 80) {
                target = leaves[static_cast<std::size_t>(
                    rng() % static_cast<unsigned>(leaves.size()))];
            }
            // choice >= 80 clears the slot.
            heap.writeField(owner, owner->b, target);
        }

        // Unrooted garbage adds allocation pressure.
        for (int junk = 0; junk < 6; ++junk) {
            (void)makeNode(heap, 5000 + round * 16 + junk,
                            /*old_gen=*/false);
        }

        if (round % 10 == 9) {
            heap.majorCollect();
        } else {
            heap.minorCollect();
        }

        Walk after = walkGraph(heap, containers);
        checkRing(heap, after, kRingSize);
        CHECK_EQ(after.cross_edges, heap.rememberedSetSize());
        CHECK(heap.rememberedSetSize() <=
              static_cast<std::size_t>(2 * (kRingSize + kContainerCount +
                                            kLeavesPerRound)));
    }

    CHECK(heap.minorGcCount() >= 100u);
    CHECK(heap.majorGcCount() >= 20u);
    CHECK(heap.promotedObjectCount() > 0u);
    CHECK(heap.compactedOldObjectCount() > 0u);

    std::cout << "stress checks=" << g_checks << " failures=" << g_failures
              << " minor_gc=" << heap.minorGcCount()
              << " major_gc=" << heap.majorGcCount()
              << " promoted=" << heap.promotedObjectCount()
              << " compacted=" << heap.compactedOldObjectCount() << '\n';
    if (g_failures != 0) {
        std::cerr << "STRESS TEST FAILED\n";
        return 1;
    }
    std::cout << "STRESS TEST PASSED\n";
    return 0;
}
