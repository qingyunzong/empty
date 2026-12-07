#pragma once

// gsb-cp: zero-third-party-dependency C++17 Reflector + DeltaFIFO core engine
// for declarative control-plane orchestrators.
//
// Typical wiring:
//   gsb::cp::ObjectCache cache;                 // local known-objects store
//   gsb::cp::DeltaFIFO fifo(gsb::cp::defaultKeyFunc, &cache);
//   gsb::cp::Reflector reflector(listerWatcher, fifo);
//   gsb::cp::ResyncLoop resync(fifo, std::chrono::minutes(1));
//   // consumer thread: fifo.pop([&](const Deltas& d){ ... cache.applyDelta ... });
//   // reflector.run(stop);

#include "gsb/cp/delta_fifo.hpp"
#include "gsb/cp/key.hpp"
#include "gsb/cp/object.hpp"
#include "gsb/cp/reflector.hpp"
#include "gsb/cp/resync_loop.hpp"
#include "gsb/cp/stop_token.hpp"
#include "gsb/cp/store.hpp"
#include "gsb/cp/version.hpp"
