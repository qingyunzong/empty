// Package banfilter implements a crash-safe, persistent ban filter.
//
// A Filter keeps ban entries keyed by an opaque entity identifier. Every
// entry carries an unban timestamp (Unix nanoseconds); an entry stops
// matching as soon as that timestamp is reached. Every state transition
// (ban / early unban) is durably recorded in a write-ahead log (WAL), so
// the set of active bans can be reconstructed exactly after a process
// kill or power loss.
//
// Concurrency: all exported methods are safe for concurrent use. Read
// paths take per-shard read locks and allocate nothing; writes are
// serialized by the WAL and apply to memory under the same global order,
// which makes races impossible and guarantees that on-disk replay
// reproduces in-memory state one-for-one.
package banfilter

import (
	"errors"
	"sync"
	"time"
)

// maxKeyLen bounds a single entity identifier. 16 MiB is far beyond any
// realistic gateway key and also bounds frame sizes when decoding.
const maxKeyLen = 16 << 20

// entry is one active ban.
type entry struct {
	until int64 // unban time as Unix nanoseconds; zero means a permanent ban
}

// shard guards a subset of the key space with its own lock so concurrent
// readers never contend on a single mutex.
type shard struct {
	mu sync.RWMutex
	m  map[string]entry
}

// Filter is a persistent ban filter. A zero value is not usable; create
// one with Open.
type Filter struct {
	wal      *wal
	shards   []*shard
	shardCnt uint64
	mask     uint64

	now func() time.Time

	closeMu sync.Mutex
	closed  bool
}

// Option configures a Filter at Open time.
type Option func(*options)

type options struct {
	shards       int
	syncInterval time.Duration
	compactAt    int64
	bufferLimit  int
	syncAlways   bool
	now          func() time.Time
	fsync        bool
}

// WithShards sets the number of map shards. It must be a power of two;
// non-power-of-two values are rounded up to the next power of two.
func WithShards(n int) Option {
	return func(o *options) { o.shards = n }
}

// WithSyncInterval sets how often buffered WAL frames are flushed to
// disk in the background. Zero selects the default (10ms).
func WithSyncInterval(d time.Duration) Option {
	return func(o *options) { o.syncInterval = d }
}

// WithSyncEachWrite makes every Ban/Unban call fsync before returning.
// It provides the strongest durability (full power-loss safety on every
// acknowledged write) at the cost of throughput.
func WithSyncEachWrite() Option {
	return func(o *options) { o.syncAlways = true }
}

// WithCompactAt sets the WAL byte size at which an automatic snapshot
// compaction is triggered. Zero disables automatic compaction.
func WithCompactAt(bytes int64) Option {
	return func(o *options) { o.compactAt = bytes }
}

// WithBufferLimit caps the in-memory WAL buffer. When the buffer grows
// past it, the appending goroutine flushes immediately.
func WithBufferLimit(bytes int) Option {
	return func(o *options) { o.bufferLimit = bytes }
}

// WithClock injects a custom clock, primarily for deterministic tests.
func WithClock(c func() time.Time) Option {
	return func(o *options) { o.now = c }
}

// withoutFSync is used by tests that exercise crash recovery on tmpfs
// where fsync semantics are irrelevant.
func withoutFSync() Option {
	return func(o *options) { o.fsync = false }
}

func defaultOptions() options {
	return options{
		shards:       32,
		syncInterval: 10 * time.Millisecond,
		compactAt:    64 << 20,
		bufferLimit:  1 << 20,
		fsync:        true,
	}
}

// ErrClosed is returned by mutating calls after Close.
var ErrClosed = errors.New("banfilter: filter is closed")

// Open creates or recovers a Filter backed by the given directory. The
// directory is created if it does not exist. On startup the latest
// snapshot (if any) is loaded first, then the WAL is replayed; a torn
// final frame from a crash is discarded rather than failing the load.
func Open(dir string, opts ...Option) (*Filter, error) {
	cfg := defaultOptions()
	for _, opt := range opts {
		opt(&cfg)
	}
	if cfg.now == nil {
		cfg.now = time.Now
	}
	n := nextPow2(cfg.shards)
	shards := make([]*shard, n)
	for i := range shards {
		shards[i] = &shard{m: make(map[string]entry)}
	}
	f := &Filter{
		shards:   shards,
		shardCnt: uint64(n),
		mask:     uint64(n) - 1,
		now:      cfg.now,
	}
	w, err := openWAL(dir, cfg, f)
	if err != nil {
		return nil, err
	}
	f.wal = w
	return f, nil
}

func nextPow2(n int) int {
	if n < 1 {
		n = 1
	}
	if n&(n-1) == 0 {
		return n
	}
	p := 1
	for p < n {
		p <<= 1
	}
	return p
}

func (f *Filter) shardFor(key string) *shard {
	return f.shards[fnv1a(key)&f.mask]
}

// fnv1a returns the 64-bit FNV-1a hash of key. Inlined on the hot path;
// one multiply-xor per byte with no allocations.
func fnv1a(s string) uint64 {
	const (
		offset64 = 14695981039346656037
		prime64  = 1099511628211
	)
	h := uint64(offset64)
	for i := 0; i < len(s); i++ {
		h ^= uint64(s[i])
		h *= prime64
	}
	return h
}

// active reports whether an entry is still banned at time nowNanos.
func (e entry) active(nowNanos int64) bool {
	return e.until == 0 || e.until > nowNanos
}

// IsBanned is the allocation-free read hot path. Expired entries are
// removed lazily when encountered.
func (f *Filter) IsBanned(key string) bool {
	s := f.shardFor(key)
	now := f.now().UnixNano()
	s.mu.RLock()
	e, ok := s.m[key]
	s.mu.RUnlock()
	if !ok {
		return false
	}
	if e.active(now) {
		return true
	}
	// Expired: promote to a write lock and drop it if still expired.
	s.mu.Lock()
	cur, ok := s.m[key]
	if ok && !cur.active(now) {
		delete(s.m, key)
	}
	s.mu.Unlock()
	return false
}

// BanUntil bans key until the given absolute time. A zero time creates a
// permanent ban. The change is written to the WAL before the in-memory
// map is updated, so a crash can never lose an acknowledged ban.
func (f *Filter) BanUntil(key string, until time.Time) error {
	var untilNanos int64
	if !until.IsZero() {
		untilNanos = until.UnixNano()
	}
	return f.apply(key, untilNanos, false)
}

// Ban bans key for ttl. A non-positive ttl creates a permanent ban.
func (f *Filter) Ban(key string, ttl time.Duration) error {
	var untilNanos int64
	if ttl > 0 {
		untilNanos = f.now().Add(ttl).UnixNano()
	}
	return f.apply(key, untilNanos, false)
}

// Unban removes the ban on key and records a persistent tombstone.
// Replaying the tombstone after restart prevents an older ban frame from
// resurrecting the key. Unbanning a key that is not banned is a no-op
// and writes nothing.
func (f *Filter) Unban(key string) error {
	return f.apply(key, 0, true)
}

func (f *Filter) apply(key string, untilNanos int64, isUnban bool) error {
	if len(key) == 0 || len(key) > maxKeyLen {
		return errors.New("banfilter: invalid key length")
	}
	f.closeMu.Lock()
	if f.closed {
		f.closeMu.Unlock()
		return ErrClosed
	}
	f.closeMu.Unlock()

	// WAL append is the serialization point: it holds wal.mu, then the
	// shard lock. Every concurrent mutation is ordered here, and replay
	// follows the exact same order.
	if err := f.wal.appendChange(key, untilNanos, isUnban); err != nil {
		return err
	}

	s := f.shardFor(key)
	s.mu.Lock()
	if isUnban {
		delete(s.m, key)
	} else {
		s.m[key] = entry{until: untilNanos}
	}
	s.mu.Unlock()
	return nil
}

// CleanExpired removes every entry whose unban timestamp has passed and
// returns the number removed. Expiry never requires WAL writes: an
// expired ban is naturally ignored during replay and snapshotting.
func (f *Filter) CleanExpired() int {
	now := f.now().UnixNano()
	removed := 0
	for _, s := range f.shards {
		s.mu.Lock()
		for k, e := range s.m {
			if !e.active(now) {
				delete(s.m, k)
				removed++
			}
		}
		s.mu.Unlock()
	}
	return removed
}

// Len returns the number of active (non-expired) bans.
func (f *Filter) Len() int {
	now := f.now().UnixNano()
	total := 0
	for _, s := range f.shards {
		s.mu.RLock()
		for _, e := range s.m {
			if e.active(now) {
				total++
			}
		}
		s.mu.RUnlock()
	}
	return total
}

// Keys returns a snapshot of currently active banned keys.
func (f *Filter) Keys() []string {
	now := f.now().UnixNano()
	out := make([]string, 0, 64)
	for _, s := range f.shards {
		s.mu.RLock()
		for k, e := range s.m {
			if e.active(now) {
				out = append(out, k)
			}
		}
		s.mu.RUnlock()
	}
	return out
}

// Sync flushes buffered WAL frames and (unless fsync was disabled)
// fsyncs the log, guaranteeing all prior writes survive power loss.
func (f *Filter) Sync() error { return f.wal.sync() }

// Compact forces a snapshot compaction regardless of WAL size.
func (f *Filter) Compact() error { return f.wal.compact() }

// Close flushes the WAL, stops the background flusher and releases file
// handles. It is safe to call multiple times.
func (f *Filter) Close() error {
	f.closeMu.Lock()
	if f.closed {
		f.closeMu.Unlock()
		return nil
	}
	f.closed = true
	f.closeMu.Unlock()
	return f.wal.close()
}

// Stats describes on-disk footprint.
type Stats struct {
	WALBytes      int64
	SnapshotBytes int64
	ActiveEntries int
}

// Stats returns current storage and entry statistics.
func (f *Filter) Stats() Stats {
	return Stats{
		WALBytes:      f.wal.size(),
		SnapshotBytes: f.wal.snapshotSize(),
		ActiveEntries: f.Len(),
	}
}
