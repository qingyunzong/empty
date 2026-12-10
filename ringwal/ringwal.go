// Package ringwal provides an alternative import path for the root wal package.
//
// The implementation is dependency-free and uses a fixed-size circular file,
// redundant generation anchors, monotonic sequences, and CRC-protected frames
// to prevent cross-wrap phantom replay and torn-tail contamination.
package ringwal

import (
	wal "prescreen.local/ps-6f7bc61f68"
)

type (
	// Config is the WAL configuration.
	Config = wal.Config
	// Record is one validated recovered record.
	Record = wal.Record
	// Report is the authoritative recovery result.
	Report = wal.Report
	// State is a writer position snapshot.
	State = wal.State
	// WAL is the concurrency-safe circular writer.
	WAL = wal.WAL
)

var (
	// Open opens or creates a circular WAL.
	Open = wal.Open
	// OpenWithReport opens the WAL and returns its recovery report.
	OpenWithReport = wal.OpenWithReport
	// New opens a WAL with path and capacity.
	New = wal.New
	// Recover reads and validates the current-generation prefix.
	Recover = wal.Recover
	// Replay recovers and invokes a callback for each record.
	Replay = wal.Replay
	// DataOffset returns the data-region start offset.
	DataOffset = wal.DataOffset
)

var (
	// ErrClosed indicates use after Close.
	ErrClosed = wal.ErrClosed
	// ErrPathRequired indicates an empty path.
	ErrPathRequired = wal.ErrPathRequired
	// ErrCapacityTooSmall indicates an unusable ring geometry.
	ErrCapacityTooSmall = wal.ErrCapacityTooSmall
	// ErrRecordTooLarge indicates a record does not fit the ring.
	ErrRecordTooLarge = wal.ErrRecordTooLarge
	// ErrPayloadTooLarge indicates a payload exceeds configured limit.
	ErrPayloadTooLarge = wal.ErrPayloadTooLarge
)
