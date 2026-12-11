package compilecache

import (
	"encoding/hex"
	"errors"
	"fmt"
)

const (
	maxKeyLen       = 4096
	maxStringLen    = 1 << 20
	maxPayloadLen   = 256 << 20
	defaultSnapshot = 64 << 20
)

// Key identifies a source file hash, compilation unit, or dependency node.
type Key string

// KeyFromBytes encodes a binary hash as a lowercase hex Key.
func KeyFromBytes(value []byte) Key {
	return Key(hex.EncodeToString(value))
}

// Valid reports whether the key is usable as a map and WAL key.
func (k Key) Valid() bool {
	return k != "" && len(k) <= maxKeyLen
}

func (k Key) String() string { return string(k) }

var (
	// ErrClosed is returned after the cache directory has been closed.
	ErrClosed = errors.New("compilecache: cache is closed")
	// ErrInvalidKey is returned for an empty or oversized key.
	ErrInvalidKey = errors.New("compilecache: invalid key")
	// ErrInvalidEntry is returned when an entry cannot be encoded safely.
	ErrInvalidEntry = errors.New("compilecache: invalid entry")
	// ErrDependencyInvalidated means a write references a key whose cascade
	// invalidation has already been committed.
	ErrDependencyInvalidated = errors.New("compilecache: dependency was invalidated")
	// ErrSnapshotCorrupt means the atomic snapshot failed checksum validation.
	ErrSnapshotCorrupt = errors.New("compilecache: corrupt snapshot")
	// ErrWALCorrupt means a complete WAL frame has an invalid checksum/format.
	ErrWALCorrupt = errors.New("compilecache: corrupt WAL frame")
)

// Artifact describes the compiled output represented by an index entry.
type Artifact struct {
	Path   string
	Digest string
	Size   int64
}

// Index is the persisted compilation artifact index payload.
type Index struct {
	Artifact string
	Digest   string
	Size     int64
	Data     []byte
}

// Entry is one source-hash-to-index record and its direct dependency edges.
type Entry struct {
	Key          Key
	Index        Index
	Dependencies []Key
}

func cloneBytes(value []byte) []byte {
	if value == nil {
		return nil
	}
	return append(make([]byte, 0, len(value)), value...)
}

func cloneKeys(values []Key) []Key {
	if values == nil {
		return nil
	}
	result := make([]Key, len(values))
	copy(result, values)
	return result
}

func cloneEntry(entry Entry) Entry {
	entry.Dependencies = cloneKeys(entry.Dependencies)
	entry.Index.Data = cloneBytes(entry.Index.Data)
	return entry
}

func normalizeEntry(entry Entry) (Entry, error) {
	if !entry.Key.Valid() {
		return Entry{}, fmt.Errorf("%w: %q", ErrInvalidKey, entry.Key)
	}
	if len(entry.Index.Artifact) > maxStringLen || len(entry.Index.Digest) > maxKeyLen {
		return Entry{}, fmt.Errorf("%w: artifact metadata too large", ErrInvalidEntry)
	}
	if entry.Index.Size < 0 {
		return Entry{}, fmt.Errorf("%w: negative artifact size", ErrInvalidEntry)
	}
	if len(entry.Index.Data) > maxPayloadLen {
		return Entry{}, fmt.Errorf("%w: index payload exceeds %d bytes", ErrInvalidEntry, maxPayloadLen)
	}
	if len(entry.Dependencies) > 1_000_000 {
		return Entry{}, fmt.Errorf("%w: too many dependencies", ErrInvalidEntry)
	}

	normalized := cloneEntry(entry)
	seen := make(map[Key]struct{}, len(normalized.Dependencies))
	dependencies := make([]Key, 0, len(normalized.Dependencies))
	for _, dependency := range normalized.Dependencies {
		if !dependency.Valid() {
			return Entry{}, fmt.Errorf("%w: empty or oversized dependency", ErrInvalidKey)
		}
		if _, ok := seen[dependency]; ok {
			continue
		}
		seen[dependency] = struct{}{}
		dependencies = append(dependencies, dependency)
	}
	normalized.Dependencies = dependencies
	return normalized, nil
}

// RecoveryReport describes what happened while opening a directory.
type RecoveryReport struct {
	SnapshotSequence           uint64
	WALFrames                  uint64
	ReplayedRecords            uint64
	TruncatedTailBytes         int64
	FellBackToPreviousSnapshot bool
}

// Stats is a consistent point-in-time summary of the cache.
type Stats struct {
	Entries         int
	DependencyEdges int
	InvalidatedKeys int
	Sequence        uint64
	WALBytes        int64
	Recovery        RecoveryReport
}

// CascadeReport identifies exactly what a cascade invalidation removed.
type CascadeReport struct {
	Root            Key
	RemovedEntries  []Key
	InvalidatedKeys []Key
}

// Durability selects the commit boundary used by ordinary writes.
type Durability int

const (
	// DurabilityProcess writes a complete WAL frame to the kernel before
	// returning. It survives SIGKILL and process crashes.
	DurabilityProcess Durability = iota
	// DurabilityFSync fsyncs every WAL frame and is appropriate for power-loss
	// durability; it is substantially slower on rotating or network storage.
	DurabilityFSync
)

type options struct {
	durability      Durability
	snapshotBytes   int64
	initialCapacity int
	logger          func(string, ...any)
}

// Option configures a Cache opened with Open.
type Option func(*options)

// WithDurability sets the WAL commit durability mode.
func WithDurability(durability Durability) Option {
	return func(current *options) { current.durability = durability }
}

// WithSnapshotThreshold sets the approximate WAL byte size that triggers a
// snapshot and WAL truncation. Zero disables automatic checkpointing.
func WithSnapshotThreshold(bytes int64) Option {
	return func(current *options) { current.snapshotBytes = bytes }
}

// WithInitialCapacity hints the number of entries expected in a long-lived
// cache. It only affects map preallocation.
func WithInitialCapacity(capacity int) Option {
	return func(current *options) {
		if capacity > 0 {
			current.initialCapacity = capacity
		}
	}
}

// WithLogger receives non-fatal background checkpoint errors.
func WithLogger(logger func(string, ...any)) Option {
	return func(current *options) { current.logger = logger }
}

func defaultOptions() options {
	return options{
		durability:    DurabilityProcess,
		snapshotBytes: defaultSnapshot,
		logger:        func(string, ...any) {},
	}
}
