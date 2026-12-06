#pragma once

#include "wtx/hazard.hpp"
#include "wtx/page.hpp"

namespace wtx {

class Engine;

// Folds the in-memory update chain of `p` into a clean disk image.
//
// If the merged image exceeds the configured page size the page is split
// into several disk pages and the parent index array is swapped atomically
// (copy-on-write). Returns one of the kAborted* results when the page is
// referenced by a hazard pointer, locked, or the parent changed underneath
// us; in all abort cases the page is left untouched.
// `exempt` is an optional hazard guard held by the caller on `p`; its slot is
// ignored by the conflict check.
ReconcileResult reconcile_page(Engine& eng, PageRef* ref, Page* p,
                               const HazardRegistry::Guard* exempt = nullptr);

} // namespace wtx
