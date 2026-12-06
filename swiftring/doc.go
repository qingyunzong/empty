// Package swiftring implements a standard-library-only Swift-style ring for a
// distributed object storage control plane.
//
// The package mirrors the OpenStack Swift ring model: the hash space is split
// into 2^partPower fixed partitions and the compact matrix
// Replica2Part2DevID[replica][partition] records the physical device hosting
// each replica. It provides:
//
//   - a Region/Zone/Server/Device four-level topology model with weighted,
//     dispersion-aware partition placement;
//   - integer and fractional replica counts (for example R=3 or R=2.5), where
//     the fractional row covers a deterministic, balanced subset of partitions;
//   - a cooldown-gated incremental rebalance engine with per-partition move
//     timestamps, a machine-auditable move log and minimal migration;
//   - overload and dispersion reports that quantify convergence;
//   - deterministic GetNodes and GetMoreNodes handoff iterators.
//
// All placement decisions are deterministic: given the same configuration,
// device set, clock and operation sequence, two builders produce identical
// rings and handoff orders.
package swiftring
