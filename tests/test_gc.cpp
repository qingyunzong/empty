// Test suite for the generational Cheney semi-space GC + remembered set.
// Pure standard library; builds with -Wall -Wextra -Wconversion -Werror.

#include "cheney_gc.hpp"

#include <cstdint>
#include <iostream>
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
            std::cerr << "[FAIL] " << __FILE__ << ':' << __LINE__                       \
                      << " CHECK(" #cond ")\n";                                        \
        }                                                                              \
    } while (0)

#define CHECK_EQ(a, b)                                                                 \
    do {                                                                               \
        auto check_actual = (a);                                                       \
        auto check_expected = (b);                                                     \
        ++g_checks;                                                                    \
        if (!(check_actual == check_expected)) {                                       \
            ++g_failures;                                                              \
            std::cerr << "[FAIL] " << __FILE__ << ':' << __LINE__                       \
                      << " CHECK_EQ(" #a ", " #b ") got " << check_actual              \
                      << " expected " << check_expected << '\n';                       \
        }                                                                              \
    } while (0)

// ---- Tiny VM object model: a two-pointer graph node ------------------------

struct Node {
    GcHeader gc; // must be the first member
    Node* a;
    Node* b;
    int id;
    int payload;
};

void scanNode(void* object, SlotVisitor& visitor) {
    Node* node = static_cast<Node*>(object);
    visitor.visit(reinterpret_cast<Word*>(&node->a));
    visitor.visit(reinterpret_cast<Word*>(&node->b));
}

Node* makeYoung(GcHeap& heap, int id, Node* a = nullptr, Node* b = nullptr) {
    Node* node = heap.allocate<Node>(1u);
    node->a = a;
    node->b = b;
    node->id = id;
    node->payload = 0x51;
    return node;
}

Node* makeOld(GcHeap& heap, int id, Node* a = nullptr, Node* b = nullptr) {
    Node* node = heap.allocateOld<Node>(1u);
    node->a = a;
    node->b = b;
    node->id = id;
    node->payload = 0x51;
    return node;
}

Node* buildYoungChain(GcHeap& heap, int base_id, int length) {
    Node* head = makeYoung(heap, base_id);
    Node* current = head;
    for (int i = 1; i < length; ++i) {
        Node* next = makeYoung(heap, base_id + i);
        current->b = next;
        current = next;
    }
    return head;
}

void verifyChain(GcHeap& heap, Node* head, int base_id, int length) {
    Node* current = head;
    for (int i = 0; i < length; ++i) {
        CHECK(current != nullptr);
        if (current == nullptr) {
            break;
        }
        CHECK_EQ(current->id, base_id + i);
        CHECK(heap.isLiveAddress(current));
        CHECK_EQ(current->gc.magic, kHeaderMagic);
        current = current->b;
    }
    CHECK(current == nullptr);
}

struct ReachInfo {
    std::unordered_map<int, Node*> by_id;
    std::unordered_set<Node*> visited;
    std::size_t total_nodes = 0;
    std::size_t cross_edges = 0; // old owner -> young target
};

// Explicit-stack graph walk (no recursion), validates every pointer slot.
ReachInfo reach(GcHeap& heap, std::vector<Node*> roots) {
    ReachInfo info;
    std::vector<Node*> stack;
    for (Node* root : roots) {
        if (root != nullptr) {
            stack.push_back(root);
        }
    }
    while (!stack.empty()) {
        Node* node = stack.back();
        stack.pop_back();
        if (node == nullptr || !info.visited.insert(node).second) {
            continue;
        }
        ++info.total_nodes;
        info.by_id.emplace(node->id, node);
        CHECK(heap.isLiveAddress(node));
        CHECK_EQ(node->gc.magic, kHeaderMagic);

        Node* slots[2] = {node->a, node->b};
        for (Node* child : slots) {
            if (child == nullptr) {
                continue;
            }
            CHECK(heap.isLiveAddress(child));
            if (heap.isOld(node) && heap.isYoung(child)) {
                ++info.cross_edges;
            }
            stack.push_back(child);
        }
    }
    return info;
}

Config smallYoungConfig(std::size_t young_bytes, std::size_t old_bytes,
                       std::uint32_t threshold) {
    Config config;
    config.young_semispace_bytes = young_bytes;
    config.old_bytes = old_bytes;
    config.tenuring_threshold = threshold;
    return config;
}

// ---- Test 1: diamond sharing + bidirectional ring over many Minor GCs ------

void test_diamond_cycle_topology() {
    std::cout << "  [1] diamond + cyclic graph across 8 minor GCs\n";
    GcHeap heap(smallYoungConfig(64u * 1024u, 256u * 1024u, 100000u),
                &scanNode);

    Node* root = makeYoung(heap, 0);
    heap.addRoot(root);

    Node* a = makeYoung(heap, 1);
    Node* b = makeYoung(heap, 2);
    Node* diamond = makeYoung(heap, 3); // shared merge point
    Node* ring1 = makeYoung(heap, 4);
    Node* ring2 = makeYoung(heap, 5);

    root->a = a;
    root->b = b;
    a->a = diamond;
    b->a = diamond; // diamond: both branches converge on `diamond`
    diamond->a = ring1;
    diamond->b = ring2;
    ring1->a = ring2;
    ring2->a = ring1; // bidirectional ring
    ring2->b = ring2; // self loop

    const Word root_old_address = reinterpret_cast<Word>(root);

    for (int round = 0; round < 8; ++round) {
        // Unrooted garbage pressures the semi-space and is reclaimed.
        for (std::size_t j = 0; j < 40; ++j) {
            const int id = 1000 + static_cast<int>(
                                      static_cast<std::size_t>(round) * 100u + j);
            (void)makeYoung(heap, id);
        }
        heap.minorCollect();

        ReachInfo info = reach(heap, {root});
        CHECK_EQ(info.total_nodes, 6u);
        CHECK_EQ(info.by_id.size(), 6u);

        Node* r0 = info.by_id.at(0);
        Node* r1 = info.by_id.at(1);
        Node* r2 = info.by_id.at(2);
        Node* d = info.by_id.at(3);
        Node* q1 = info.by_id.at(4);
        Node* q2 = info.by_id.at(5);

        // Edge topology with post-GC updated addresses.
        CHECK(r0->a == r1);
        CHECK(r0->b == r2);
        CHECK(r1->a == d);
        CHECK(r2->a == d);
        CHECK(r1->a == r2->a); // diamond sharing preserved (same address)
        CHECK(d->a == q1);
        CHECK(d->b == q2);
        CHECK(q1->a == q2);   // ring forward edge updated
        CHECK(q2->a == q1);   // ring back edge updated
        CHECK(q2->b == q2);   // self loop updated

        // Every graph edge is a current-generation address: no stale From ptr.
        CHECK_EQ(heap.rememberedSetSize(), 0u);

        if (round == 0) {
            // Cheney really moved the root and wrote the in-place forward word.
            Node* old_root =
                reinterpret_cast<Node*>(root_old_address);
            CHECK(root != old_root);
            CHECK_EQ(heap.forwardingOf(
                         reinterpret_cast<void*>(root_old_address)),
                     reinterpret_cast<Word>(root));
        }
    }
}

// ---- Test 2: Remembered set keeps old->young edges alive and exact ----------

void test_remembered_set_protects_young() {
    std::cout << "  [2] remembered set protects young targets from reclamation\n";
    GcHeap heap(smallYoungConfig(32u * 1024u, 256u * 1024u, 100000u),
                &scanNode);

    Node* old_parent = makeOld(heap, 10);
    Node* old_root = old_parent;
    heap.addRoot(old_root);

    Node* child = makeYoung(heap, 20);
    Node* child_a = makeYoung(heap, 21);
    Node* child_b = makeYoung(heap, 22);
    child->a = child_a;
    child->b = child_b;

    heap.writeField(old_parent, old_parent->a, child);
    CHECK_EQ(heap.rememberedSetSize(), 1u);

    // Dedup: rewriting the same source slot keeps a single entry.
    heap.writeField(old_parent, old_parent->a, child);
    CHECK_EQ(heap.rememberedSetSize(), 1u);

    Node* old_other = makeOld(heap, 11);
    heap.writeField(old_other, old_other->a, child);
    CHECK_EQ(heap.rememberedSetSize(), 2u);
    // Barrier with an old target drops the slot from the remembered set.
    heap.writeField(old_other, old_other->a, old_parent);
    CHECK_EQ(heap.rememberedSetSize(), 1u);

    // Many unrelated old objects: Minor GC must not scan their payloads.
    for (int i = 0; i < 80; ++i) {
        Node* unrelated = makeOld(heap, 1000 + i);
        unrelated->a = old_parent;
    }

    const std::uint64_t scanned_before = heap.minorScannedObjectCount();
    heap.minorCollect();
    const std::uint64_t scanned_delta =
        heap.minorScannedObjectCount() - scanned_before;
    const std::uint64_t expected_scanned =
        static_cast<std::uint64_t>(heap.youngObjectCount()) +
        static_cast<std::uint64_t>(heap.lastMinorPromotedCount());
    CHECK_EQ(scanned_delta, expected_scanned);
    CHECK_EQ(heap.youngObjectCount(), 3u);
    CHECK_EQ(heap.rememberedSetSize(), 1u);

    Node* moved_child = old_root->a;
    CHECK(moved_child != child); // RS-driven evacuation updated the slot
    CHECK_EQ(moved_child->id, 20);
    CHECK_EQ(moved_child->a->id, 21);
    CHECK_EQ(moved_child->b->id, 22);
    CHECK(heap.isYoung(moved_child));

    for (int round = 0; round < 5; ++round) {
        for (std::size_t j = 0; j < 30; ++j) {
            const int id = 2000 + static_cast<int>(
                                      static_cast<std::size_t>(round) * 100u + j);
            (void)makeYoung(heap, id);
        }
        heap.minorCollect();

        CHECK_EQ(heap.rememberedSetSize(), 1u);
        Node* current = old_root->a;
        CHECK_EQ(current->id, 20);
        CHECK_EQ(current->a->id, 21);
        CHECK_EQ(current->b->id, 22);
        CHECK(heap.isYoung(current));

        ReachInfo info = reach(heap, {old_root});
        CHECK_EQ(info.total_nodes, 4u); // old_parent + child + 2 grandchildren
        CHECK_EQ(info.cross_edges, heap.rememberedSetSize());
    }
}

// ---- Test 3: remembered entries vanish when their target is promoted ------

void test_remembered_set_shrinks_on_promotion() {
    std::cout << "  [3] remembered set shrinks as target reaches threshold\n";
    GcHeap heap(smallYoungConfig(16u * 1024u, 256u * 1024u, 2u), &scanNode);

    Node* old_parent = makeOld(heap, 30);
    Node* old_root = old_parent;
    heap.addRoot(old_root);

    Node* young = makeYoung(heap, 31);
    heap.writeField(old_parent, old_parent->a, young);
    CHECK_EQ(heap.rememberedSetSize(), 1u);

    heap.minorCollect(); // survival #1: age 0 -> 1, below threshold 2
    CHECK_EQ(heap.rememberedSetSize(), 1u);
    CHECK(heap.isYoung(old_root->a));
    CHECK_EQ(old_root->a->id, 31);
    CHECK_EQ(heap.ageOf(old_root->a), 1u);

    heap.minorCollect(); // survival #2: age 1 -> 2 => promote
    CHECK_EQ(heap.rememberedSetSize(), 0u); // entry auto-removed
    Node* promoted = old_root->a;
    CHECK(heap.isOld(promoted));
    CHECK_EQ(promoted->id, 31);
    CHECK_EQ(heap.ageOf(promoted), 2u);

    for (int round = 0; round < 4; ++round) {
        heap.minorCollect();
        CHECK_EQ(heap.rememberedSetSize(), 0u);
        CHECK_EQ(old_root->a->id, 31);
        CHECK(heap.isOld(old_root->a));
    }
}

// ---- Test 4: RS churn: promotion of owner re-registers younger successor ---

void test_remembered_set_lifecycle_churn() {
    std::cout << "  [4] RS re-registration while a chain promotes gradually\n";
    GcHeap heap(smallYoungConfig(32u * 1024u, 256u * 1024u, 3u), &scanNode);

    Node* old_parent = makeOld(heap, 40);
    Node* old_root = old_parent;
    heap.addRoot(old_root);

    Node* y = makeYoung(heap, 31);
    heap.writeField(old_parent, old_parent->a, y);

    heap.minorCollect(); // GC1: y age 1
    CHECK_EQ(heap.rememberedSetSize(), 1u);
    CHECK_EQ(heap.ageOf(old_root->a), 1u);

    // A younger child z is added after GC1 via a young->young direct link.
    Node* y_current = old_root->a;
    Node* z = makeYoung(heap, 32);
    y_current->a = z;

    heap.minorCollect(); // GC2: y age 2 (stays), z age 1
    CHECK_EQ(heap.rememberedSetSize(), 1u);
    Node* y2 = old_root->a;
    CHECK(heap.isYoung(y2));
    CHECK_EQ(heap.ageOf(y2), 2u);
    CHECK_EQ(y2->a->id, 32);
    CHECK(heap.isYoung(y2->a));

    heap.minorCollect(); // GC3: y promotes (age 3); z stays young (age 2)
    CHECK_EQ(heap.rememberedSetSize(), 1u); // new old y -> young z slot
    Node* y3 = old_root->a;
    CHECK(heap.isOld(y3));
    CHECK_EQ(y3->id, 31);
    Node* z3 = y3->a;
    CHECK(heap.isYoung(z3));
    CHECK_EQ(z3->id, 32);
    ReachInfo info3 = reach(heap, {old_root});
    CHECK_EQ(info3.total_nodes, 3u);
    CHECK_EQ(info3.cross_edges, heap.rememberedSetSize());

    heap.minorCollect(); // GC4: z reaches threshold and promotes
    CHECK_EQ(heap.rememberedSetSize(), 0u);
    CHECK(heap.isOld(old_root->a));
    CHECK(heap.isOld(old_root->a->a));
    CHECK_EQ(old_root->a->a->id, 32);

    for (int round = 0; round < 3; ++round) {
        heap.minorCollect();
        CHECK_EQ(heap.rememberedSetSize(), 0u);
        CHECK_EQ(old_root->a->id, 31);
        CHECK_EQ(old_root->a->a->id, 32);
    }
}

// ---- Test 5: premature promotion when ToSpace cannot hold the live set -----

void test_premature_promotion() {
    std::cout << "  [5] premature promotion under ToSpace budget exhaustion\n";
    constexpr std::size_t kSemiBytes = 16u * 1024u;
    constexpr std::size_t kToBudget = 4u * 1024u;
    Config config = smallYoungConfig(kSemiBytes, 512u * 1024u, 100000u);
    config.cheney_to_evacuation_bytes = kToBudget;
    GcHeap heap(config, &scanNode);

    Node* old_parent = makeOld(heap, 40);
    Node* old_root = old_parent;
    heap.addRoot(old_root);

    constexpr int kChainLength = 200;
    Node* head = buildYoungChain(heap, 1, kChainLength);
    heap.writeField(old_parent, old_parent->a, head);

    const std::size_t per_object = alignUp(sizeof(Node), kSlotAlign);
    const std::size_t fits_in_to = kToBudget / per_object;
    CHECK(fits_in_to > 0u);
    CHECK(fits_in_to < static_cast<std::size_t>(kChainLength));
    // The whole chain fits inside the physical 16 KiB From semi while being
    // built, so construction never triggers an automatic collection.
    CHECK(static_cast<std::size_t>(kChainLength) * per_object <= kSemiBytes);

    heap.minorCollect();
    CHECK(heap.promotedObjectCount() > 0u);
    CHECK_EQ(heap.lastMinorPromotedCount(),
             static_cast<std::size_t>(kChainLength) - fits_in_to);
    CHECK_EQ(heap.promotedObjectCount(),
             static_cast<std::uint64_t>(kChainLength) -
                 static_cast<std::uint64_t>(fits_in_to));

    verifyChain(heap, old_root->a, 1, kChainLength);
    CHECK_EQ(heap.rememberedSetSize(), 1u);
    ReachInfo info = reach(heap, {old_root});
    CHECK_EQ(info.total_nodes,
             static_cast<std::size_t>(kChainLength) + 1u);
    CHECK_EQ(info.cross_edges, heap.rememberedSetSize());

    // A second scavenge keeps the compacted young prefix stable.
    heap.minorCollect();
    verifyChain(heap, old_root->a, 1, kChainLength);
    CHECK_EQ(heap.rememberedSetSize(), 1u);
    ReachInfo info2 = reach(heap, {old_root});
    CHECK_EQ(info2.cross_edges, heap.rememberedSetSize());
    CHECK_EQ(heap.promotedObjectCount(),
             static_cast<std::uint64_t>(kChainLength) -
                 static_cast<std::uint64_t>(fits_in_to));
}

// ---- Test 6: mixed generations over many rounds; RS invariant always exact --

void test_generational_mixed_invariant() {
    std::cout << "  [6] mixed old/young graphs, RS invariant over 10 rounds\n";
    GcHeap heap(smallYoungConfig(32u * 1024u, 256u * 1024u, 2u), &scanNode);

    Node* old1 = makeOld(heap, 60);
    Node* root1 = old1;
    Node* old2 = makeOld(heap, 61);
    Node* root2 = old2;
    heap.addRoot(root1);
    heap.addRoot(root2);

    constexpr int kChainLength = 40;
    Node* chain1 = buildYoungChain(heap, 100, kChainLength);
    Node* chain2 = buildYoungChain(heap, 200, kChainLength);
    heap.writeField(old1, old1->a, chain1);
    heap.writeField(old2, old2->a, chain2);
    CHECK_EQ(heap.rememberedSetSize(), 2u);

    for (int round = 0; round < 10; ++round) {
        for (std::size_t j = 0; j < 20; ++j) {
            const int id = 3000 + static_cast<int>(
                                      static_cast<std::size_t>(round) * 100u + j);
            (void)makeYoung(heap, id);
        }
        heap.minorCollect();

        verifyChain(heap, root1->a, 100, kChainLength);
        verifyChain(heap, root2->a, 200, kChainLength);

        ReachInfo info = reach(heap, {root1, root2});
        CHECK_EQ(info.cross_edges, heap.rememberedSetSize());
        CHECK(info.total_nodes >= 2u * static_cast<std::size_t>(kChainLength) +
                                    2u);
    }

    // Threshold 2 plus 10 rounds promotes every chain; RS drains to zero.
    CHECK_EQ(heap.rememberedSetSize(), 0u);
    CHECK(heap.isOld(root1->a));
    CHECK(heap.isOld(root2->a));
    verifyChain(heap, root1->a, 100, kChainLength);
    verifyChain(heap, root2->a, 200, kChainLength);
}

// ---- Test 7: Major GC on full old gen, mark-compact + RS rebuild -----------

void test_major_gc_and_compaction() {
    std::cout << "  [7] old-space-full Major GC with compaction\n";
    GcHeap heap(smallYoungConfig(32u * 1024u, 64u * 1024u, 100000u),
                &scanNode);

    // Dead old prefix: the live object below must be compacted off this gap.
    for (int i = 0; i < 64; ++i) {
        (void)heap.allocateOld<Node>(0u);
    }

    Node* live = makeOld(heap, 7);
    Node* live_root = live;
    heap.addRoot(live_root);

    Node* young_child = makeYoung(heap, 70);
    heap.writeField(live, live->a, young_child);
    const Word live_address_before = reinterpret_cast<Word>(live_root);

    // Flood old generation with unreachable garbage; allocation auto-runs Major.
    for (int i = 0; i < 4000; ++i) {
        (void)heap.allocateOld<Node>(0u);
    }
    CHECK(heap.majorGcCount() >= 1u);
    CHECK(heap.compactedOldObjectCount() >= 1u);

    heap.majorCollect(); // explicit full collection
    CHECK(heap.majorGcCount() >= 2u);

    CHECK_EQ(live_root->id, 7);
    CHECK(heap.isOld(live_root));
    // Mark-compact moved the live object and rewrote the registered root slot.
    CHECK(reinterpret_cast<Word>(live_root) != live_address_before);

    CHECK_EQ(live_root->a->id, 70);
    CHECK(heap.isYoung(live_root->a));
    CHECK_EQ(heap.rememberedSetSize(), 1u);

    ReachInfo info = reach(heap, {live_root});
    CHECK_EQ(info.total_nodes, 2u);
    CHECK_EQ(info.cross_edges, heap.rememberedSetSize());

    // Old allocation keeps working after compaction reclaimed the flood.
    Node* after = makeOld(heap, 99);
    CHECK(after != nullptr);
    CHECK_EQ(after->id, 99);
    CHECK_EQ(heap.oldObjectCount(), 2u);

    // A final minor still updates the young child correctly.
    heap.minorCollect();
    CHECK_EQ(live_root->a->id, 70);
    CHECK(heap.isYoung(live_root->a));
    ReachInfo info2 = reach(heap, {live_root});
    CHECK_EQ(info2.cross_edges, heap.rememberedSetSize());
}

// ---- Test 8: allocation-pressure triggers Minor GC automatically -------------

void test_allocation_triggers_minor() {
    std::cout << "  [8] bump allocation triggers automatic Minor GC\n";
    GcHeap heap(smallYoungConfig(4096u, 64u * 1024u, 100000u), &scanNode);

    Node* root = makeYoung(heap, 1);
    heap.addRoot(root);

    const std::uint64_t minors_before = heap.minorGcCount();
    for (int i = 0; i < 300; ++i) {
        (void)makeYoung(heap, 500 + i);
    }
    CHECK(heap.minorGcCount() > minors_before);
    CHECK_EQ(root->id, 1);
    CHECK(heap.isLiveAddress(root));

    ReachInfo info = reach(heap, {root});
    CHECK_EQ(info.total_nodes, 1u);
}

// ---- Test 9: shared target resolved via forwarding still registers RS slots
//
// Regression for the Cheney forward-hit path: when a freshly promoted old
// object has two slots sharing one young target, the second slot is resolved
// through the target's in-place forwarding word while scanning the promoted
// owner.  Both source slots must be recorded in the remembered set so later
// minor collections update every alias (diamond sharing across promotion).
void test_shared_forward_rs_registration() {
    std::cout << "  [9] shared forward resolution registers every RS slot\n";
    GcHeap heap(smallYoungConfig(64u * 1024u, 256u * 1024u, 2u), &scanNode);

    Node* parent = makeOld(heap, 70);
    Node* parent_root = parent;
    heap.addRoot(parent_root);

    // O survives GC1 (age 0 -> 1, below threshold 2) and stays young.
    Node* owner_young = makeYoung(heap, 71);
    heap.writeField(parent, parent->a, owner_young);
    heap.minorCollect();
    CHECK_EQ(heap.rememberedSetSize(), 1u);

    Node* owner = parent_root->a;
    CHECK(heap.isYoung(owner));
    CHECK_EQ(heap.ageOf(owner), 1u);

    // T is allocated one collection later so at GC2 it stays young
    // (age 0 -> 1) while O ages 1 -> 2 and is promoted.
    Node* shared_target = makeYoung(heap, 72);
    owner->a = shared_target;
    owner->b = shared_target; // two aliases of the same target

    heap.minorCollect(); // GC2: O promotes; T copied to To; aliases converge
    Node* promoted_owner = parent_root->a;
    CHECK(heap.isOld(promoted_owner));
    CHECK_EQ(promoted_owner->id, 71);
    CHECK(promoted_owner->a == promoted_owner->b);
    CHECK(heap.isYoung(promoted_owner->a));
    CHECK_EQ(promoted_owner->a->id, 72);

    // Both old-owned alias slots must be in the remembered set.
    CHECK_EQ(heap.rememberedSetSize(), 2u);
    ReachInfo info = reach(heap, {parent_root});
    CHECK_EQ(info.total_nodes, 3u); // parent, O, T
    CHECK_EQ(info.cross_edges, 2u); // O->T via two distinct slots
    CHECK_EQ(info.cross_edges, heap.rememberedSetSize());

    // GC3 promotes T as well; both alias slots (including the forward-resolved
    // second alias) must be updated and remain identical.
    heap.minorCollect();
    CHECK(promoted_owner->a == promoted_owner->b);
    CHECK(heap.isLiveAddress(promoted_owner->a));
    CHECK_EQ(promoted_owner->a->id, 72);
    CHECK_EQ(heap.rememberedSetSize(), 0u); // all edges now old -> old

    for (int round = 0; round < 3; ++round) {
        heap.minorCollect();
        CHECK(promoted_owner->a == promoted_owner->b);
        CHECK(heap.isOld(promoted_owner->a));
        CHECK_EQ(promoted_owner->a->id, 72);
    }
}

} // namespace

int main() {
    std::cout << "cheney_gc C++17 test suite\n";
    test_diamond_cycle_topology();
    test_remembered_set_protects_young();
    test_remembered_set_shrinks_on_promotion();
    test_remembered_set_lifecycle_churn();
    test_premature_promotion();
    test_generational_mixed_invariant();
    test_major_gc_and_compaction();
    test_allocation_triggers_minor();
    test_shared_forward_rs_registration();

    std::cout << "\nchecks=" << g_checks << " failures=" << g_failures << '\n';
    if (g_failures != 0) {
        std::cerr << "CHENEY_GC TESTS FAILED\n";
        return 1;
    }
    std::cout << "ALL CHENEY_GC TESTS PASSED\n";
    return 0;
}
