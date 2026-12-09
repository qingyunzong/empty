// Package mvccwatermark provides lock-free MVCC snapshot watermark tracking,
// durable cleanup landmarks, and cross-layer tombstone retention decisions.
//
// The package is intended for multi-layer storage engines that merge high layers
// into lower layers. A Registry records every active read view in a monotonic
// sequence coordinate. Watermark returns a safe lower bound for the oldest view
// that can still observe a version. Cleanup planners use that bound together
// with version successor sequences and layer topology before deleting history
// or tombstones.
//
// LandmarkStore persists the last durable cleanup boundary with an atomic
// rename, file sync, directory sync, and CRC check. It allows a recovery
// sweep to distinguish an acknowledged boundary from a partially written one.
package mvccwatermark
