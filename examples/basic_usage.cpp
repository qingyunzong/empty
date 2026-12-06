// Minimal embeddable usage example for cheney_gc.hpp.
//
// Build with the project CMake target `gc_example`, or directly:
//   g++ -std=c++17 -Wall -Wextra -Wconversion -Werror -Iinclude
//   g++ -std=c++17 examples/basic_usage.cpp -o basic_usage

#include "cheney_gc.hpp"

#include <iostream>

using namespace cheney_gc;

// The embedder's object model: GcHeader must be the first member.
struct Cell {
    GcHeader header;
    Cell* next;
    Cell* peer;
    int value;
};

// Tell the GC which fields are pointer slots.
void scanCell(void* object, SlotVisitor& visitor) {
    Cell* cell = static_cast<Cell*>(object);
    visitor.visit(reinterpret_cast<Word*>(&cell->next));
    visitor.visit(reinterpret_cast<Word*>(&cell->peer));
}

Cell* makeCell(GcHeap& heap, int value) {
    Cell* cell = heap.allocate<Cell>();
    cell->next = nullptr;
    cell->peer = nullptr;
    cell->value = value;
    return cell;
}

int main() {
    Config config;
    config.young_semispace_bytes = 64u * 1024u;
    config.old_bytes = 256u * 1024u;
    config.tenuring_threshold = 2;

    GcHeap heap(config, &scanCell);

    // A root slot: the local variable itself is registered, so the GC updates
    // it when the object moves during Cheney evacuation.
    Cell* root = makeCell(heap, 0);
    heap.addRoot(root);

    Cell* a = makeCell(heap, 1);
    Cell* b = makeCell(heap, 2);
    Cell* shared = makeCell(heap, 3);
    root->next = a;
    root->peer = b;
    a->next = shared; // diamond: both branches converge on `shared`
    b->next = shared;
    shared->peer = shared; // self cycle

    // An old-generation container holding a young pointer: the write barrier
    // records the source slot in the remembered set.
    Cell* oldContainer = heap.allocateOld<Cell>();
    oldContainer->value = 99;
    heap.addRoot(oldContainer);
    heap.writeField(oldContainer, oldContainer->next, shared);

    for (int round = 0; round < 5; ++round) {
        for (int junk = 0; junk < 32; ++junk) {
            (void)makeCell(heap, 100 + junk); // unreachable garbage
        }
        heap.minorCollect();

        // Post-GC pointers are the updated addresses.
        if (root->next->next != root->peer->next ||
            root->next->next->value != 3 ||
            root->next->next->peer != root->next->next) {
            std::cerr << "graph integrity check failed at round " << round
                      << '\n';
            return 1;
        }
        if (oldContainer->next->value != 3) {
            std::cerr << "remembered-set edge lost at round " << round << '\n';
            return 1;
        }
    }

    heap.majorCollect();
    if (oldContainer->next->value != 3 || root->next->next->value != 3) {
        std::cerr << "post-major integrity check failed\n";
        return 1;
    }

    std::cout << "cheney_gc example OK: minor=" << heap.minorGcCount()
              << " major=" << heap.majorGcCount()
              << " remembered=" << heap.rememberedSetSize() << '\n';
    return 0;
}
