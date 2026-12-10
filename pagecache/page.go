package pagecache

import (
	"errors"
	"sync"
	"sync/atomic"
)

// Sentinel errors returned by the cache.
var (
	// ErrClosed is returned after Close (or while Close is draining).
	ErrClosed = errors.New("pagecache: cache is closed")
	// ErrTornPage is returned when a data-page checksum or header is invalid.
	ErrTornPage = errors.New("pagecache: torn or corrupt data page")
	// ErrTornLog is reported when the WAL ends in a partial/corrupt frame.
	ErrTornLog = errors.New("pagecache: torn WAL tail ignored during recovery")
)

const (
	defaultShardCount = 64
	defaultPageSize   = 4096
	defaultCapacity   = 10000
	minPerShard       = 16
	flushBatchMax     = 32
)

// Loader fetches the initial contents of page id into dst when the page is
// not resident in the cache. At most one loader call is ever in flight for a
// given page id (single-flight). Returning a non-nil error makes the load
// fail for every waiting caller; dst must not be retained by the loader.
type Loader func(id uint64, dst []byte) error

// Options configures a Cache. The zero value is usable and yields sensible
// defaults.
type Options struct {
	// PageSize is the fixed on-disk and in-memory page size. It is recorded
	// in the superblock and must not change across reopens of the same files.
	PageSize int
	// Capacity bounds the number of resident pages (best effort; dirty or
	// pinned pages are never evicted).
	Capacity int
	// ShardCount is the number of independent lock shards. Values that are
	// not positive default to 64. More shards reduce contention but add
	// memory overhead.
	ShardCount int
	// Loader supplies page contents on cache miss. When nil, missing pages
	// are materialized as zero-filled.
	Loader Loader
	// AutoCheckpoint truncates the WAL once it holds more than this many
	// durable frames. Zero disables automatic checkpointing.
	AutoCheckpoint int
}

// Stats is a point-in-time snapshot of cache counters.
type Stats struct {
	Hits       uint64
	Misses     uint64
	Loads      uint64
	Evictions  uint64
	Resident   int
	Dirty      int
	Queued     int
	DurableLSN uint64
	NextLSN    uint64
}

// Page is one fixed-size cache frame. A Page is valid for use only between
// the Cache.Get that returned it and its matching Page.Unpin call.
type Page struct {
	id    uint64
	data  []byte
	ready chan struct{}

	mu       sync.Mutex
	loading  atomic.Bool
	resident atomic.Bool
	loadErr  atomic.Value // error, published before ready is closed
	refs     int32
	lsn      uint64
	dirty    atomic.Bool
	queued   bool // guarded by flushQueue.mu
	dirtySeq atomic.Uint64

	elem *ringElement
}

// ID returns the physical page identifier.
func (p *Page) ID() uint64 { return p.id }

// LSN returns the log sequence number of the most recent applied update.
func (p *Page) LSN() uint64 {
	p.mu.Lock()
	v := p.lsn
	p.mu.Unlock()
	return v
}

func (p *Page) storeLoadError(err error) {
	if err != nil {
		p.loadErr.Store(err)
	}
}

func (p *Page) loadError() error {
	if v := p.loadErr.Load(); v != nil {
		return v.(error)
	}
	return nil
}

// Data returns the page payload. The returned slice aliases cache memory: it
// must not be used after Unpin, and concurrent writers must coordinate via
// Cache.Update rather than mutating the slice directly.
func (p *Page) Data() []byte { return p.data }

// Copy appends a copy of the page payload to dst (allocating when dst is too
// small) and returns it. It may be called while the page is pinned.
func (p *Page) Copy(dst []byte) []byte {
	p.mu.Lock()
	dst = append(dst, p.data...)
	p.mu.Unlock()
	return dst
}

// Unpin releases one reference previously taken by Cache.Get. It must be
// called exactly once per Get.
func (p *Page) Unpin() {
	atomic.AddInt32(&p.refs, -1)
}

// Cache is a sharded, crash-safe page cache backed by a data file and a
// write-ahead log. It is safe for concurrent use by many goroutines.
type Cache struct {
	pageSize int
	shards   []*shard
	perShard int
	loader   Loader

	ds  *dataStore
	wal *walWriter
	fq  *flushQueue

	nextLSN     atomic.Uint64
	durableLSN  atomic.Uint64
	dirtySeq    atomic.Uint64
	framesCount atomic.Int64

	hits      atomic.Uint64
	misses    atomic.Uint64
	loads     atomic.Uint64
	evictions atomic.Uint64

	autoCheckpoint int

	inflight sync.WaitGroup
	closeMu  sync.RWMutex
	closed   bool
	closeCh  chan struct{}

	stopFlusher chan struct{}
	doneFlusher chan struct{}

	fatalMu sync.Mutex
	fatal   error
}

// PageSize returns the fixed page size used by this cache.
func (c *Cache) PageSize() int { return c.pageSize }

type shard struct {
	mu    sync.RWMutex
	pages map[uint64]*Page
	ring  pageRing
}

func (c *Cache) shardFor(id uint64) *shard {
	// Fibonacci hashing spreads ids (often contiguous) across shards.
	const prime64 = 11400714819323198485
	return c.shards[(id*prime64)>>58&uint64(len(c.shards)-1)]
}

func (c *Cache) markFatal(err error) {
	if err == nil {
		return
	}
	c.fatalMu.Lock()
	if c.fatal == nil {
		c.fatal = err
	}
	c.fatalMu.Unlock()
}

func (c *Cache) fatalErr() error {
	c.fatalMu.Lock()
	err := c.fatal
	c.fatalMu.Unlock()
	return err
}

// beginOp rejects new work once Close starts and tracks in-flight operations
// so Close can wait for every page reference taken through the cache.
func (c *Cache) beginOp() bool {
	c.closeMu.RLock()
	if c.closed {
		c.closeMu.RUnlock()
		return false
	}
	c.inflight.Add(1)
	c.closeMu.RUnlock()
	return true
}

func (c *Cache) endOp() { c.inflight.Done() }
