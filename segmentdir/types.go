package segmentdir

import (
	"errors"
	"time"
)

// ErrClosed is returned when an operation is attempted on a closed directory.
var ErrClosed = errors.New("segmentdir: directory closed")

// ErrOverlap is returned when registering or committing segments would leave
// two active segments whose [MinKey, MaxKey] ranges intersect.
var ErrOverlap = errors.New("segmentdir: key range overlap with active segment")

// ErrInvalid is returned for malformed arguments, such as a segment whose
// MinKey is greater than its MaxKey or an empty commit batch.
var ErrInvalid = errors.New("segmentdir: invalid argument")

// ErrNotFound is returned when a referenced segment id does not exist.
var ErrNotFound = errors.New("segmentdir: segment not found")

// KeyRange is the inclusive [MinKey, MaxKey] key space covered by a segment.
// Keys are application-defined ordered byte strings; the directory never
// interprets their contents.
type KeyRange struct {
	MinKey []byte
	MaxKey []byte
}

// Segment is the public, immutable description of one data segment.
//
// File is the application-chosen file name holding the segment data inside the
// directory root. It must be a plain base name (no path separators, no empty
// string). The directory does not interpret the file contents.
type Segment struct {
	// ID is assigned by the directory and is unique for its lifetime.
	ID uint64

	// File is the base name of the segment data file within the root.
	File string

	// MinKey / MaxKey define the inclusive key range owned by the segment.
	MinKey []byte
	MaxKey []byte

	// Size is the application-provided segment size in bytes. It is metadata
	// only and is used for Stats.
	Size int64

	// Created is the wall-clock time at which the segment was registered.
	CreatedAt time.Time
}

// Clone returns a deep copy of the segment so callers can retain it without
// pinning the directory's internal byte slices.
func (s Segment) Clone() Segment {
	out := s
	out.MinKey = append([]byte(nil), s.MinKey...)
	out.MaxKey = append([]byte(nil), s.MaxKey...)
	return out
}

func (s Segment) rangeOf() KeyRange {
	return KeyRange{MinKey: s.MinKey, MaxKey: s.MaxKey}
}

// ReclaimFunc reclaims the storage backing an obsolete segment. The default
// implementation removes the segment file from the directory root. Returning
// an error leaves the segment queued for a later retry.
//
// Implementations must be safe for concurrent invocation for distinct
// segments; the directory guarantees a given segment is reclaimed at most once
// concurrently.
type ReclaimFunc func(file string) error

// Config configures a directory opened with Open.
type Config struct {
	// SyncAlways fsyncs the manifest after every state transition. With it
	// false (the zero value), records are written immediately but fsynced in
	// the background every SyncInterval. In both modes a process kill cannot
	// corrupt the journal; SyncAlways additionally protects against power loss.
	SyncAlways bool

	// SyncInterval is the background manifest fsync interval. Zero selects a
	// one second default. Ignored when SyncAlways is true.
	SyncInterval time.Duration

	// Reclaim overrides the segment storage reclamation logic. Nil uses
	// os.Remove on the segment file inside the root.
	Reclaim ReclaimFunc

	// NoReclaim disables all storage reclamation. Obsolete segments are still
	// removed from the active set and journaled; their files are swept on the
	// next open unless an application-managed reclaimer handles them.
	NoReclaim bool

	// SegmentFileSync makes Register and Commit fsync newly written segment
	// data before journaling them. It is only meaningful for callers that use
	// WriteSegmentFile; applications that manage segment files themselves
	// should leave it false and fsync before registering when required.
	SegmentFileSync bool
}
