// gc/validator.hpp - Offline cross-validation utilities (test assertions only).
//
// CrossValidator compares the incremental GC's surviving heap against a
// complete Stop-The-World DFS reachability computation driven through the
// same reflection scan interface. It also checks the tri-color invariants at
// quiescent interleaving points. This header is not needed by embedders.

#pragma once

#include "gc/gc.hpp"

#include <cstddef>
#include <string>
#include <unordered_set>
#include <vector>

namespace gc::testing {

struct ValidationReport {
    bool ok = true;

    std::size_t reachableCount = 0; // STW DFS reachable from registered roots
    std::size_t heapCount = 0;      // Objects currently in the GC heap
    std::size_t missingCount = 0;   // Reachable but absent from heap (BUG)
    std::size_t extraCount = 0;     // In heap but not DFS-reachable
    std::size_t danglingEdges = 0;  // Strong edge leaving the GC heap (BUG)
    std::size_t blackToWhiteEdges = 0;
    std::size_t grayWorklistMismatch = 0;

    std::vector<std::string> errors;

    void addError(std::string message) {
        ok = false;
        errors.push_back(std::move(message));
    }
};

class CrossValidator {
public:
    explicit CrossValidator(GC& gc) : gc_(gc) {}

    // Snapshot of every object currently linked in the heap.
    std::unordered_set<GcObject*> heapSet() const {
        std::unordered_set<GcObject*> result;
        gc_.forEachObject([&](GcObject* object) { result.insert(object); });
        return result;
    }

    // Full STW DFS reachability from all registered root slots using the
    // reflection interface. Edges that leave the heap are reported as
    // dangling instead of being dereferenced.
    std::unordered_set<GcObject*> dfsReachable(
        ValidationReport* report = nullptr) const {
        std::unordered_set<GcObject*> visited;
        std::vector<GcObject*> stack;

        for (std::size_t i = 0; i < gc_.rootSlotCount(); ++i) {
            RootSlot* slot = gc_.rootSlotAt(i);
            if (slot != nullptr && slot->value != nullptr) {
                stack.push_back(slot->value);
            }
        }

        const std::unordered_set<GcObject*> heap = heapSet();

        class DfsScanner : public Scanner {
        public:
            DfsScanner(const std::unordered_set<GcObject*>& heap,
                       std::vector<GcObject*>& stack,
                       ValidationReport* report)
                : heap_(heap), stack_(stack), report_(report) {}

            void ref(GcObject* target) override {
                if (target == nullptr) {
                    return;
                }
                if (heap_.find(target) == heap_.end()) {
                    if (report_ != nullptr) {
                        ++report_->danglingEdges;
                        report_->addError(
                            "strong reference points outside the GC heap");
                    }
                    return;
                }
                stack_.push_back(target);
            }

        private:
            const std::unordered_set<GcObject*>& heap_;
            std::vector<GcObject*>& stack_;
            ValidationReport* report_;
        };

        DfsScanner scanner(heap, stack, report);

        while (!stack.empty()) {
            GcObject* object = stack.back();
            stack.pop_back();
            if (!visited.insert(object).second) {
                continue;
            }
            if (heap.find(object) == heap.end()) {
                if (report != nullptr) {
                    report->addError(
                        "DFS-reachable object is not in the GC heap "
                        "(soundness violation)");
                }
                continue;
            }
            object->gcScan(scanner);
        }

        if (report != nullptr) {
            report->reachableCount = visited.size();
            report->heapCount = heap.size();
            for (GcObject* object : visited) {
                if (heap.find(object) == heap.end()) {
                    ++report->missingCount;
                }
            }
            for (GcObject* object : heap) {
                if (visited.find(object) == visited.end()) {
                    ++report->extraCount;
                }
            }
            if (report->missingCount != 0 || report->danglingEdges != 0) {
                report->ok = false;
            }
        }
        return visited;
    }

    // Soundness cross-check: every STW-DFS-reachable object must survive in
    // the incremental GC heap and every strong edge must stay inside the
    // heap. `extraCount` (heap but not currently reachable) is expected
    // immediately after an SATB cycle because of floating garbage; it must
    // vanish after a further quiescent cycle.
    ValidationReport checkSoundness() const {
        ValidationReport report;
        dfsReachable(&report);
        return report;
    }

    // Tri-color invariant check at a mutator-quiescent point (between step
    // calls):
    //   1. A black object must not directly reference a white object.
    //   2. Every gray object is exactly the mark worklist contents.
    //   3. No strong edge leaves the heap.
    ValidationReport checkTriColorInvariant() const {
        ValidationReport report;
        const auto heap = heapSet();

        class ColorScanner : public Scanner {
        public:
            ColorScanner(const std::unordered_set<GcObject*>& heap,
                          ValidationReport& report)
                : heap_(heap), report_(report) {}

            void ref(GcObject* target) override {
                if (target == nullptr) {
                    return;
                }
                if (heap_.find(target) == heap_.end()) {
                    ++report_.danglingEdges;
                    report_.addError(
                        "tri-color scan found edge outside the GC heap");
                    return;
                }
                if (target->gcColor() == Color::White) {
                    ++report_.blackToWhiteEdges;
                    report_.addError(
                        "black object references a white object");
                }
            }

        private:
            const std::unordered_set<GcObject*>& heap_;
            ValidationReport& report_;
        };

        ColorScanner scanner(heap, report);
        std::size_t grayInHeap = 0;

        gc_.forEachObject([&](GcObject* object) {
            if (object->gcColor() == Color::Gray) {
                ++grayInHeap;
            }
            if (object->gcColor() == Color::Black) {
                object->gcScan(scanner);
            }
        });

        const std::size_t worklistSize = gc_.grayWorklist().size();
        if (grayInHeap != worklistSize) {
            report.grayWorklistMismatch = 1;
            report.addError("gray object count does not match mark worklist");
        }
        if (report.blackToWhiteEdges != 0 || report.danglingEdges != 0 ||
            report.grayWorklistMismatch != 0) {
            report.ok = false;
        }
        report.heapCount = heap.size();
        return report;
    }

    // Runs both checks and merges the reports.
    ValidationReport checkAll() const {
        ValidationReport soundness = checkSoundness();
        ValidationReport colors = checkTriColorInvariant();
        ValidationReport merged;
        merged.ok = soundness.ok && colors.ok;
        merged.reachableCount = soundness.reachableCount;
        merged.heapCount = soundness.heapCount;
        merged.missingCount = soundness.missingCount;
        merged.extraCount = soundness.extraCount;
        merged.danglingEdges = soundness.danglingEdges + colors.danglingEdges;
        merged.blackToWhiteEdges = colors.blackToWhiteEdges;
        merged.grayWorklistMismatch = colors.grayWorklistMismatch;
        merged.errors.insert(merged.errors.end(), soundness.errors.begin(),
                             soundness.errors.end());
        merged.errors.insert(merged.errors.end(), colors.errors.begin(),
                             colors.errors.end());
        return merged;
    }

private:
    GC& gc_;
};

} // namespace gc::testing
