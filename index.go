package mvcc

import (
	"fmt"
	"os"
	"path/filepath"
	"reflect"
	"sort"
	"strconv"
	"sync"
	"sync/atomic"
)

const (
	defaultShards      = 64
	defaultGCInterval  = 4096
	maxShardCandidates = 1 << 20
)

// Options controls an Index. The zero value is a valid in-memory configuration.
type Options struct {
	// Shards is the number of independently locked key shards. Values are
	// rounded up to a power of two. The default is 64.
	Shards int

	// GCInterval is the number of committed writes between incremental
	// reclamation passes. Zero disables automatic reclamation; Collect can
	// still be called explicitly. The default is 4096.
	GCInterval int

	// GCOnSnapshotClose requests a reclamation pass when a snapshot is closed.
	// The pass uses the same dirty-key shortcut as automatic collection and is
	// a no-op when no key has received a new version.
	GCOnSnapshotClose bool

	// SyncWrites fsyncs the WAL before a mutation becomes visible to readers.
	// This gives power-loss durability at a significant throughput cost.
	// Without it, writes still reach the operating system before returning and
	// survive process crashes.
	SyncWrites bool

	// CheckpointOnClose writes a final checkpoint and truncates the WAL when a
	// persistent index is closed.
	CheckpointOnClose bool

	// ReadOnly rejects all mutations.
	ReadOnly bool

	// MaxValueBytes, when positive, rejects values larger than this size.
	MaxValueBytes int
}

// Config is an alias for Options.
type Config = Options

// Option is a functional option accepted by New and Open.
type Option func(*Options)

// WithShards sets the number of independently locked shards.
func WithShards(n int) Option {
	return func(o *Options) { o.Shards = n }
}

// WithGCInterval sets the number of writes between incremental collections.
func WithGCInterval(n int) Option {
	return func(o *Options) { o.GCInterval = n }
}

// WithGCOnSnapshotClose enables or disables collection on snapshot release.
func WithGCOnSnapshotClose(enabled bool) Option {
	return func(o *Options) { o.GCOnSnapshotClose = enabled }
}

// WithSyncWrites enables fsync-before-publish WAL durability.
func WithSyncWrites(enabled bool) Option {
	return func(o *Options) { o.SyncWrites = enabled }
}

// WithCheckpointOnClose enables or disables a final checkpoint during Close.
func WithCheckpointOnClose(enabled bool) Option {
	return func(o *Options) { o.CheckpointOnClose = enabled }
}

// WithReadOnly opens the index without allowing mutations.
func WithReadOnly(enabled bool) Option {
	return func(o *Options) { o.ReadOnly = enabled }
}

// WithMaxValueBytes limits the size of a value accepted by Put.
func WithMaxValueBytes(n int) Option {
	return func(o *Options) { o.MaxValueBytes = n }
}

func makeOptions(opts []Option) Options {
	o := Options{
		Shards:            defaultShards,
		GCInterval:        defaultGCInterval,
		GCOnSnapshotClose: true,
		CheckpointOnClose: true,
	}
	for _, opt := range opts {
		if opt != nil {
			opt(&o)
		}
	}
	if o.Shards <= 0 {
		o.Shards = defaultShards
	}
	o.Shards = nextPowerOfTwo(o.Shards)
	if o.Shards > maxShardCandidates {
		o.Shards = maxShardCandidates
	}
	return o
}

// DefaultOptions returns the options used when no option is supplied.
func DefaultOptions() Options { return makeOptions(nil) }

func nextPowerOfTwo(n int) int {
	if n <= 1 {
		return 1
	}
	p := 1
	for p < n {
		p <<= 1
	}
	return p
}

// version is one immutable version of a key. A version is published exactly
// once; its seq, val, deleted, and next fields are never changed afterwards.
// Compaction builds new nodes and swaps a chain head instead of mutating an
// existing node, which keeps concurrent readers safe without hazard pointers.
type version struct {
	seq     uint64
	val     []byte
	deleted bool
	next    *version
}

type shard struct {
	mu      sync.RWMutex
	entries map[string]*version
	// dirty contains keys whose chains contain more than one version. It is
	// cleared after a collection pass and re-populated only for keys that
	// still need a future pass.
	dirty map[string]struct{}
	// stale contains keys whose chains retain a version pivot for active
	// snapshots. They only need another pass when the set of active snapshots
	// changes (or a new version is written).
	stale    map[string]struct{}
	staleGen uint64
}

// Index is a concurrent multi-version key/value index. Methods on Index are
// safe for concurrent use.
type Index struct {
	opts   Options
	path   string
	shards []shard

	writeMu sync.Mutex
	seq     atomic.Uint64
	closed  atomic.Bool

	readerMu  sync.Mutex
	readers   map[uint64]uint64
	nextRead  uint64
	snapshots atomic.Int64
	readerGen atomic.Uint64

	gcMu sync.Mutex

	versionCount atomic.Int64
	liveKeys     atomic.Int64
	writes       atomic.Uint64
	reads        atomic.Uint64
	deletes      atomic.Uint64
	reclaimed    atomic.Uint64
	collections  atomic.Uint64

	wal  *wal
	lock *fileLock

	writesSinceGC int
}

// MVCCIndex is an alias kept for callers that prefer the explicit name.
type MVCCIndex = Index

// Store is an alias for Index.
type Store = Index

// Engine is an alias for Index.
type Engine = Index

// Key is the byte-slice form accepted by the index.
type Key = []byte

// Value is the byte-slice form returned by the index.
type Value = []byte

// Sequence is a committed sequence number.
type Sequence = uint64

func newIndex(opts Options, path string, lk *fileLock, w *wal) *Index {
	idx := &Index{
		opts:    opts,
		path:    path,
		shards:  make([]shard, opts.Shards),
		readers: make(map[uint64]uint64),
		wal:     w,
		lock:    lk,
	}
	for i := range idx.shards {
		idx.shards[i].entries = make(map[string]*version)
	}
	return idx
}

// New creates an in-memory index.
func New(opts ...Option) *Index {
	return newIndex(makeOptions(opts), "", nil, nil)
}

// NewIndex creates an in-memory index. It is an alias for New.
func NewIndex(opts ...Option) *Index { return New(opts...) }

// NewMVCCIndex creates an in-memory index.
func NewMVCCIndex(opts ...Option) *Index { return New(opts...) }

// NewMemory creates an in-memory index.
func NewMemory(opts ...Option) *Index { return New(opts...) }

// InMemory creates an in-memory index.
func InMemory(opts ...Option) *Index { return New(opts...) }

// Open opens or creates a persistent index rooted at dir. The directory
// contains a checkpoint, a write-ahead log, and a process lock file.
func Open(dir string, opts ...Option) (*Index, error) {
	o := makeOptions(opts)
	if dir == "" {
		return New(opts...), nil
	}
	if o.ReadOnly {
		if _, err := os.Stat(dir); err != nil {
			return nil, fmt.Errorf("mvcc: open read-only directory: %w", err)
		}
	} else if err := os.MkdirAll(dir, 0o755); err != nil {
		return nil, fmt.Errorf("mvcc: create directory: %w", err)
	}
	st, err := os.Stat(dir)
	if err != nil {
		return nil, fmt.Errorf("mvcc: stat directory: %w", err)
	}
	if !st.IsDir() {
		return nil, fmt.Errorf("%w: %s is not a directory", ErrInvalidPath, dir)
	}

	lk, err := acquireFileLock(filepath.Join(dir, "LOCK"), !o.ReadOnly)
	if err != nil {
		return nil, err
	}
	idx := newIndex(o, dir, lk, nil)
	if err := idx.recover(); err != nil {
		_ = lk.Close()
		return nil, err
	}
	if o.ReadOnly {
		return idx, nil
	}
	w, err := openWAL(filepath.Join(dir, "WAL"), o.SyncWrites)
	if err != nil {
		_ = lk.Close()
		return nil, err
	}
	idx.wal = w
	return idx, nil
}

// OpenIndex is an alias for Open.
func OpenIndex(dir string, opts ...Option) (*Index, error) { return Open(dir, opts...) }

// OpenMVCCIndex is an alias for Open.
func OpenMVCCIndex(dir string, opts ...Option) (*Index, error) { return Open(dir, opts...) }

// MustOpen opens a persistent index and panics on error.
func MustOpen(dir string, opts ...Option) *Index {
	idx, err := Open(dir, opts...)
	if err != nil {
		panic(err)
	}
	return idx
}

// Path reports the persistence directory, or "" for an in-memory index.
func (idx *Index) Path() string { return idx.path }

// Persistent reports whether the index has durable storage.
func (idx *Index) Persistent() bool { return idx.path != "" }

// ReadOnly reports whether mutations are rejected.
func (idx *Index) ReadOnly() bool { return idx.opts.ReadOnly }

// Closed reports whether Close has been called.
func (idx *Index) Closed() bool { return idx.closed.Load() }

// Seq returns the last committed sequence number.
func (idx *Index) Seq() uint64 { return idx.seq.Load() }

// Sequence returns the last committed sequence number.
func (idx *Index) Sequence() uint64 { return idx.seq.Load() }

// Len returns the number of keys whose current value is live.
func (idx *Index) Len() int { return int(idx.liveKeys.Load()) }

// Size returns the number of keys whose current value is live.
func (idx *Index) Size() int { return idx.Len() }

func (idx *Index) shardFor(key string) *shard {
	h := hashString(key)
	return &idx.shards[h&(uint64(len(idx.shards))-1)]
}

func hashString(s string) uint64 {
	// FNV-1a with a final avalanche step. The final mix improves the low
	// bits used for shard selection.
	h := uint64(1469598103934665603)
	for i := 0; i < len(s); i++ {
		h ^= uint64(s[i])
		h *= 1099511628211
	}
	h ^= h >> 33
	h *= 0xff51afd7ed558ccd
	h ^= h >> 33
	return h
}

func keyToString(key any) (string, error) {
	switch k := key.(type) {
	case nil:
		return "", nil
	case string:
		return k, nil
	case []byte:
		return string(k), nil
	case fmt.Stringer:
		return k.String(), nil
	case int:
		return strconv.Itoa(k), nil
	case int8:
		return strconv.FormatInt(int64(k), 10), nil
	case int16:
		return strconv.FormatInt(int64(k), 10), nil
	case int32:
		return strconv.FormatInt(int64(k), 10), nil
	case int64:
		return strconv.FormatInt(k, 10), nil
	case uint:
		return strconv.FormatUint(uint64(k), 10), nil
	case uint8:
		return strconv.FormatUint(uint64(k), 10), nil
	case uint16:
		return strconv.FormatUint(uint64(k), 10), nil
	case uint32:
		return strconv.FormatUint(uint64(k), 10), nil
	case uint64:
		return strconv.FormatUint(k, 10), nil
	default:
		if b, ok := reflectByteSlice(key); ok {
			return string(b), nil
		}
		return "", ErrUnsupportedKey
	}
}

func valueToBytes(value any) ([]byte, error) {
	switch v := value.(type) {
	case nil:
		return nil, nil
	case []byte:
		return v, nil
	case string:
		return []byte(v), nil
	case fmt.Stringer:
		return []byte(v.String()), nil
	case int:
		return []byte(strconv.Itoa(v)), nil
	case int8:
		return []byte(strconv.FormatInt(int64(v), 10)), nil
	case int16:
		return []byte(strconv.FormatInt(int64(v), 10)), nil
	case int32:
		return []byte(strconv.FormatInt(int64(v), 10)), nil
	case int64:
		return []byte(strconv.FormatInt(v, 10)), nil
	case uint:
		return []byte(strconv.FormatUint(uint64(v), 10)), nil
	case uint8:
		return []byte(strconv.FormatUint(uint64(v), 10)), nil
	case uint16:
		return []byte(strconv.FormatUint(uint64(v), 10)), nil
	case uint32:
		return []byte(strconv.FormatUint(uint64(v), 10)), nil
	case uint64:
		return []byte(strconv.FormatUint(v, 10)), nil
	case float32:
		return []byte(strconv.FormatFloat(float64(v), 'g', -1, 32)), nil
	case float64:
		return []byte(strconv.FormatFloat(v, 'g', -1, 64)), nil
	case bool:
		return []byte(strconv.FormatBool(v)), nil
	default:
		if b, ok := reflectByteSlice(value); ok {
			return b, nil
		}
		return nil, ErrUnsupportedValue
	}
}

func reflectByteSlice(v any) ([]byte, bool) {
	rv := reflect.ValueOf(v)
	if rv.Kind() != reflect.Slice || rv.Type().Elem().Kind() != reflect.Uint8 {
		return nil, false
	}
	return rv.Bytes(), true
}

func cloneBytes(b []byte) []byte {
	if len(b) == 0 {
		return nil
	}
	cp := make([]byte, len(b))
	copy(cp, b)
	return cp
}

// Put inserts or replaces the value for key. The call returns after the
// version is durable in the WAL (when configured) and visible to new readers.
func (idx *Index) Put(key, value any) error {
	k, err := keyToString(key)
	if err != nil {
		return err
	}
	v, err := valueToBytes(value)
	if err != nil {
		return err
	}
	if max := idx.opts.MaxValueBytes; max > 0 && len(v) > max {
		return fmt.Errorf("%w: value has %d bytes, limit is %d", ErrUnsupportedValue, len(v), max)
	}
	return idx.putString(k, cloneBytes(v))
}

func (idx *Index) putString(k string, v []byte) error {
	idx.writeMu.Lock()
	if idx.closed.Load() {
		idx.writeMu.Unlock()
		return ErrClosed
	}
	if idx.opts.ReadOnly {
		idx.writeMu.Unlock()
		return ErrReadOnly
	}
	seq := idx.seq.Load() + 1
	if idx.wal != nil {
		if err := idx.wal.append(seq, walPut, k, v); err != nil {
			idx.writeMu.Unlock()
			return err
		}
	}
	sh := idx.shardFor(k)
	sh.mu.Lock()
	old := sh.entries[k]
	if old == nil || old.deleted {
		idx.liveKeys.Add(1)
	}
	nv := &version{seq: seq, val: v, next: old}
	sh.entries[k] = nv
	if old != nil {
		if sh.dirty == nil {
			sh.dirty = make(map[string]struct{}, 8)
		}
		sh.dirty[k] = struct{}{}
	}
	sh.mu.Unlock()
	idx.seq.Store(seq)
	idx.versionCount.Add(1)
	idx.writes.Add(1)
	idx.writesSinceGC++
	needGC := idx.shouldCollectLocked()
	idx.writeMu.Unlock()
	if needGC {
		idx.collect()
	}
	return nil
}

// Set is an alias for Put.
func (idx *Index) Set(key, value any) error { return idx.Put(key, value) }

// Insert is an alias for Put.
func (idx *Index) Insert(key, value any) error { return idx.Put(key, value) }

// Update is an alias for Put.
func (idx *Index) Update(key, value any) error { return idx.Put(key, value) }

// PutBytes is a typed convenience wrapper.
func (idx *Index) PutBytes(key, value []byte) error { return idx.Put(key, value) }

// PutString is a typed convenience wrapper.
func (idx *Index) PutString(key, value string) error { return idx.Put(key, value) }

// Delete removes key by publishing a tombstone version. It reports ErrClosed
// only when the index is closed; deleting a missing key is a successful
// no-op.
func (idx *Index) Delete(key any) error {
	k, err := keyToString(key)
	if err != nil {
		return err
	}
	return idx.deleteString(k)
}

func (idx *Index) deleteString(k string) error {
	idx.writeMu.Lock()
	if idx.closed.Load() {
		idx.writeMu.Unlock()
		return ErrClosed
	}
	if idx.opts.ReadOnly {
		idx.writeMu.Unlock()
		return ErrReadOnly
	}
	_, err := idx.deleteLocked(k)
	needGC := idx.shouldCollectLocked()
	idx.writeMu.Unlock()
	if err != nil {
		return err
	}
	if needGC {
		idx.collect()
	}
	return nil
}

// deleteLocked assumes writeMu is held and returns whether a live value was
// tombstoned by this call.
func (idx *Index) deleteLocked(k string) (bool, error) {
	sh := idx.shardFor(k)
	sh.mu.RLock()
	old := sh.entries[k]
	sh.mu.RUnlock()
	if old == nil || old.deleted {
		return false, nil
	}
	seq := idx.seq.Load() + 1
	if idx.wal != nil {
		if err := idx.wal.append(seq, walDelete, k, nil); err != nil {
			return false, err
		}
	}
	sh.mu.Lock()
	old = sh.entries[k]
	if old == nil || old.deleted {
		sh.mu.Unlock()
		return false, nil
	}
	nv := &version{seq: seq, deleted: true, next: old}
	sh.entries[k] = nv
	if sh.dirty == nil {
		sh.dirty = make(map[string]struct{}, 8)
	}
	sh.dirty[k] = struct{}{}
	sh.mu.Unlock()
	idx.seq.Store(seq)
	idx.versionCount.Add(1)
	idx.liveKeys.Add(-1)
	idx.writes.Add(1)
	idx.deletes.Add(1)
	idx.writesSinceGC++
	return true, nil
}

// Del is an alias for Delete.
func (idx *Index) Del(key any) error { return idx.Delete(key) }

// Remove deletes key and reports whether a live value was present.
func (idx *Index) Remove(key any) bool {
	k, err := keyToString(key)
	if err != nil {
		return false
	}
	existed, _ := idx.deleteIfExistsString(k)
	return existed
}

// DeleteIfExists deletes key and reports whether a live value was present.
func (idx *Index) DeleteIfExists(key any) (bool, error) {
	k, err := keyToString(key)
	if err != nil {
		return false, err
	}
	return idx.deleteIfExistsString(k)
}

func (idx *Index) deleteIfExistsString(k string) (bool, error) {
	idx.writeMu.Lock()
	if idx.closed.Load() {
		idx.writeMu.Unlock()
		return false, ErrClosed
	}
	if idx.opts.ReadOnly {
		idx.writeMu.Unlock()
		return false, ErrReadOnly
	}
	existed, err := idx.deleteLocked(k)
	needGC := idx.shouldCollectLocked()
	idx.writeMu.Unlock()
	if err != nil {
		return false, err
	}
	if needGC {
		idx.collect()
	}
	return existed, nil
}

// Get returns the current value for key. The returned bytes are a private
// copy and may be modified by the caller. A missing or deleted key returns
// (nil, false).
func (idx *Index) Get(key any) ([]byte, bool) {
	k, err := keyToString(key)
	if err != nil {
		return nil, false
	}
	idx.reads.Add(1)
	sh := idx.shardFor(k)
	sh.mu.RLock()
	v := sh.entries[k]
	sh.mu.RUnlock()
	if v == nil || v.deleted {
		return nil, false
	}
	return cloneBytes(v.val), true
}

// GetBytes is an alias for Get.
func (idx *Index) GetBytes(key any) ([]byte, bool) { return idx.Get(key) }

// Lookup is an alias for Get.
func (idx *Index) Lookup(key any) ([]byte, bool) { return idx.Get(key) }

// Read is an alias for Get.
func (idx *Index) Read(key any) ([]byte, bool) { return idx.Get(key) }

// GetString returns a string value. It avoids returning a mutable byte slice.
func (idx *Index) GetString(key any) (string, bool) {
	k, err := keyToString(key)
	if err != nil {
		return "", false
	}
	idx.reads.Add(1)
	sh := idx.shardFor(k)
	sh.mu.RLock()
	v := sh.entries[k]
	sh.mu.RUnlock()
	if v == nil || v.deleted {
		return "", false
	}
	return string(v.val), true
}

// Has reports whether key has a live current value.
func (idx *Index) Has(key any) bool {
	k, err := keyToString(key)
	if err != nil {
		return false
	}
	sh := idx.shardFor(k)
	sh.mu.RLock()
	v := sh.entries[k]
	sh.mu.RUnlock()
	return v != nil && !v.deleted
}

// Exists is an alias for Has.
func (idx *Index) Exists(key any) bool { return idx.Has(key) }

// Contains is an alias for Has.
func (idx *Index) Contains(key any) bool { return idx.Has(key) }

// Count returns the number of live keys.
func (idx *Index) Count() int { return idx.Len() }

// DeleteKey is an alias for Delete.
func (idx *Index) DeleteKey(key any) error { return idx.Delete(key) }

func (idx *Index) shouldCollectLocked() bool {
	if idx.opts.GCInterval <= 0 {
		return false
	}
	if idx.writesSinceGC >= idx.opts.GCInterval {
		idx.writesSinceGC = 0
		return true
	}
	return false
}

// Stats is a point-in-time snapshot of index counters. Version counts are
// exact; byte estimates are deliberately conservative.
type Stats struct {
	Keys              int
	LiveKeys          int
	Versions          int64
	LiveVersions      int64
	OldVersions       int64
	ReclaimedVersions uint64
	Snapshots         int64
	MinSnapshotSeq    uint64
	Sequence          uint64
	Writes            uint64
	Reads             uint64
	Deletes           uint64
	Collections       uint64
	Bytes             int64
}

// Stats returns current counters.
func (idx *Index) Stats() Stats {
	keys, bytes := idx.keyAndByteCounts()
	versions := idx.versionCount.Load()
	old := versions - int64(keys)
	if old < 0 {
		old = 0
	}
	live := idx.liveKeys.Load()
	idx.readerMu.Lock()
	min := idx.minSnapshotSeqLocked()
	snaps := int64(len(idx.readers))
	idx.readerMu.Unlock()
	return Stats{
		Keys:              keys,
		LiveKeys:          int(live),
		Versions:          versions,
		LiveVersions:      live,
		OldVersions:       old,
		ReclaimedVersions: idx.reclaimed.Load(),
		Snapshots:         snaps,
		MinSnapshotSeq:    min,
		Sequence:          idx.seq.Load(),
		Writes:            idx.writes.Load(),
		Reads:             idx.reads.Load(),
		Deletes:           idx.deletes.Load(),
		Collections:       idx.collections.Load(),
		Bytes:             bytes,
	}
}

func (idx *Index) keyAndByteCounts() (int, int64) {
	keys := 0
	var bytes int64
	for i := range idx.shards {
		sh := &idx.shards[i]
		sh.mu.RLock()
		for k, v := range sh.entries {
			keys++
			bytes += int64(len(k) + 16)
			if v != nil {
				bytes += int64(len(v.val) + 48)
			}
		}
		sh.mu.RUnlock()
	}
	return keys, bytes
}

// SnapshotCount returns the number of live snapshot registrations.
func (idx *Index) SnapshotCount() int {
	idx.readerMu.Lock()
	n := len(idx.readers)
	idx.readerMu.Unlock()
	return n
}

// MinSnapshotSeq returns the oldest active snapshot sequence. When no
// snapshot is active it returns Sequence()+1.
func (idx *Index) MinSnapshotSeq() uint64 {
	idx.readerMu.Lock()
	v := idx.minSnapshotSeqLocked()
	idx.readerMu.Unlock()
	return v
}

func (idx *Index) minSnapshotSeqLocked() uint64 {
	if len(idx.readers) == 0 {
		return idx.seq.Load() + 1
	}
	min := ^uint64(0)
	for _, seq := range idx.readers {
		if seq < min {
			min = seq
		}
	}
	return min
}

// Keys returns the current visible keys. The result is a stable copy.
func (idx *Index) Keys() [][]byte {
	snap := idx.Snapshot()
	if snap.Err() != nil {
		return nil
	}
	defer snap.Close()
	return snap.Keys()
}

// Range calls fn for every key/value visible to a current snapshot. Returning
// false from fn stops the iteration.
func (idx *Index) Range(fn func(key, value []byte) bool) error {
	snap := idx.Snapshot()
	if err := snap.Err(); err != nil {
		snap.Close()
		return err
	}
	defer snap.Close()
	return snap.Range(fn)
}

// Scan is an alias for Range.
func (idx *Index) Scan(fn func(key, value []byte) bool) error { return idx.Range(fn) }

// batchApply is used only by recovery. It bypasses the WAL and reader
// coordination because recover runs before the index is published.
func (idx *Index) replayPut(seq uint64, k string, v []byte) {
	sh := idx.shardFor(k)
	sh.mu.Lock()
	old := sh.entries[k]
	if old == nil || old.deleted {
		idx.liveKeys.Add(1)
	}
	sh.entries[k] = &version{seq: seq, val: v, next: old}
	sh.mu.Unlock()
	idx.versionCount.Add(1)
	if seq > idx.seq.Load() {
		idx.seq.Store(seq)
	}
}

func (idx *Index) replayDelete(seq uint64, k string) {
	sh := idx.shardFor(k)
	sh.mu.Lock()
	old := sh.entries[k]
	if old == nil || old.deleted {
		sh.mu.Unlock()
		if seq > idx.seq.Load() {
			idx.seq.Store(seq)
		}
		return
	}
	sh.entries[k] = &version{seq: seq, deleted: true, next: old}
	sh.mu.Unlock()
	idx.versionCount.Add(1)
	idx.liveKeys.Add(-1)
	if seq > idx.seq.Load() {
		idx.seq.Store(seq)
	}
}

func (idx *Index) loadCheckpointEntry(seq uint64, k string, v []byte) {
	sh := idx.shardFor(k)
	sh.mu.Lock()
	sh.entries[k] = &version{seq: seq, val: v}
	sh.mu.Unlock()
	idx.versionCount.Add(1)
	idx.liveKeys.Add(1)
	if seq > idx.seq.Load() {
		idx.seq.Store(seq)
	}
}

// sortSeqs sorts ascending in place and removes duplicates.
func sortSeqs(seqs []uint64) []uint64 {
	if len(seqs) < 2 {
		return seqs
	}
	sort.Slice(seqs, func(i, j int) bool { return seqs[i] < seqs[j] })
	out := seqs[:1]
	for _, v := range seqs[1:] {
		if v != out[len(out)-1] {
			out = append(out, v)
		}
	}
	return out
}
