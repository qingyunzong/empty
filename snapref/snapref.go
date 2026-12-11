// Package snapref implements a crash-safe, persistent registry of read-only
// snapshot views over a monotonically advancing global commit version.
//
// The package answers three questions atomically, across goroutines and
// across arbitrary process crashes:
//
//   - What is the current and the durable global commit version?
//   - Which snapshot views are still alive and which version does each pin?
//   - Up to which version is it provably safe to physically reclaim data?
//
// Correctness invariants that survive every crash (SIGKILL included):
//
//  1. A registered view can never point at a reclaimed version. A reclaim
//     watermark is made durable in an atomic checkpoint BEFORE any user data
//     deletion is permitted. Any view whose version is below the durable
//     watermark must therefore already have been durable as released.
//  2. The global version never moves backwards and a released/used version is
//     never re-issued. Replay starts from the highest durable value and only
//     applies strictly greater advances.
//  3. Torn tails cannot poison the store. Every journal frame and checkpoint
//     is length-prefixed and CRC protected; an incomplete or corrupt tail is
//     truncated atomically on recovery.
//
// Throughput design: registration, release and version advance never touch the
// filesystem on the caller's goroutine. Mutations are buffered in lock
// sharded queues and group-committed by a background flusher, so hot paths
// contain only a shard mutex, a map operation and a slice append.
package snapref

import (
	"errors"
	"fmt"
	"os"
	"path/filepath"
	"sync"
	"sync/atomic"
	"time"
)

// Frame type tags stored in the journal.
const (
	frameAdvance     byte = 1
	frameRegister    byte = 2 // arg = view id; followed by frameRegisterVer
	frameRelease     byte = 3 // arg = view id
	frameRegisterVer byte = 4 // arg = pinned version of preceding register
)

const (
	frameMagic uint32 = 0x53524632 // "SRF2"
	frameLen          = 20         // magic(4)+type(1)+reserved(3)+arg(8)+crc(4)

	ckptMagic   uint32 = 0x53434b31 // "SCK1"
	ckptVersion uint32 = 1
	ckptHdrLen         = 12

	journalName    = "journal.log"
	checkpointName = "checkpoint.ckp"
	checkpointTmp  = "checkpoint.tmp"

	defaultShards        = 16
	defaultFlushInterval = 10 * time.Millisecond
	defaultMaxJournal    = 4 << 20 // 4 MiB before a checkpoint compacts
)

var (
	// ErrClosed is returned by mutating calls after Close.
	ErrClosed = errors.New("snapref: manager is closed")
	// ErrReleased is returned when Release is invoked more than once.
	ErrReleased = errors.New("snapref: view already released")
	// ErrCorrupt is returned when durable state cannot be decoded safely.
	ErrCorrupt = errors.New("snapref: corrupt persistent state")
	// ErrStaleVersion is returned when an advance does not strictly increase
	// the global version.
	ErrStaleVersion = errors.New("snapref: version must be strictly greater than the current version")
)

// Reclaimer is invoked by Manager.Reclaim once a watermark has been made
// durable. Implementations physically delete data belonging to versions
// strictly below watermark. A failure is safe: no in-memory state is
// consumed, the watermark stays durable and the call may be retried.
type Reclaimer interface {
	ReclaimBelow(watermark uint64) error
}

// ReclaimFunc adapts a plain function to Reclaimer.
type ReclaimFunc func(watermark uint64) error

// ReclaimBelow implements Reclaimer.
func (f ReclaimFunc) ReclaimBelow(watermark uint64) error { return f(watermark) }

// Options configures a Manager opened with Open.
type Options struct {
	// Directory holds journal.log and checkpoint.ckp. Created if missing.
	Directory string
	// Shards reduces mutex contention on the hot path. Defaults to 16.
	Shards int
	// FlushInterval bounds group-commit latency. Defaults to 10ms.
	FlushInterval time.Duration
	// MaxJournalBytes forces a checkpoint compaction when the journal grows
	// past this size. Defaults to 4 MiB.
	MaxJournalBytes int64
}

// ViewInfo describes one currently active snapshot view.
type ViewInfo struct {
	ID      uint64
	Version uint64
}

// Stats is a point-in-time snapshot of manager counters.
type Stats struct {
	GlobalVersion  uint64
	DurableVersion uint64
	SafeWatermark  uint64
	ActiveViews    int
	JournalBytes   int64
	Registers      uint64
	Releases       uint64
	Advances       uint64
	Flushes        uint64
	Checkpoints    uint64
	TornFrames     uint64
}

// View is a read-only snapshot pinning a specific global version. The view
// keeps every version <= its pinned version reclaim-ineligible until Release.
// View values are safe to pass around, but applications should call Release on
// the logical view exactly once; duplicate releases return ErrReleased.
type View struct {
	id      uint64
	version uint64
	mgr     *Manager
}

// ID returns the unique view identifier.
func (v View) ID() uint64 { return v.id }

// Version returns the global version pinned by this view.
func (v View) Version() uint64 { return v.version }

// Release unpins the view. The first call returns nil; every subsequent call
// returns ErrReleased.
func (v View) Release() error {
	return v.mgr.release(v.id)
}

type shard struct {
	mu       sync.Mutex
	views    map[uint64]uint64 // view id -> pinned version
	released map[uint64]struct{}
	frames   []byte // pending encoded journal frames
	alt      []byte // double buffer used while flushing
}

// Manager owns the durable view registry. One Manager per on-disk directory.
type Manager struct {
	dir        string
	shardsN    uint64
	shards     []*shard
	flushEvery time.Duration
	maxJournal int64

	commitMu sync.Mutex // serialises journal fsync / checkpoint / reclaim
	journal  *os.File
	jSize    int64

	// globalVersion is the in-memory (possibly not yet durable) version.
	globalVersion atomic.Uint64
	// durableVersion is the highest version covered by an fsync/checkpoint.
	durableVersion atomic.Uint64
	// safeWatermark is the highest watermark ever made durable for reclaim.
	safeWatermark atomic.Uint64

	nextID atomic.Uint64
	closed atomic.Bool

	done    chan struct{}
	stopped sync.WaitGroup

	cntReg   atomic.Uint64
	cntRel   atomic.Uint64
	cntAdv   atomic.Uint64
	cntFlush atomic.Uint64
	cntCkpt  atomic.Uint64
	cntTorn  atomic.Uint64
}

// Open recovers durable state from dir (creating it when absent) and starts
// the background group-commit flusher.
func Open(opts Options) (*Manager, error) {
	if opts.Directory == "" {
		return nil, errors.New("snapref: Options.Directory is required")
	}
	if err := os.MkdirAll(opts.Directory, 0o755); err != nil {
		return nil, fmt.Errorf("snapref: create directory: %w", err)
	}

	n := opts.Shards
	if n <= 0 {
		n = defaultShards
	}
	if n&(n-1) != 0 {
		return nil, errors.New("snapref: Options.Shards must be a power of two")
	}
	interval := opts.FlushInterval
	if interval <= 0 {
		interval = defaultFlushInterval
	}
	maxJ := int64(opts.MaxJournalBytes)
	if maxJ <= 0 {
		maxJ = defaultMaxJournal
	}

	m := &Manager{
		dir:        opts.Directory,
		shardsN:    uint64(n),
		shards:     make([]*shard, n),
		flushEvery: interval,
		maxJournal: maxJ,
		done:       make(chan struct{}),
	}
	for i := range m.shards {
		m.shards[i] = &shard{
			views:    make(map[uint64]uint64, 64),
			released: make(map[uint64]struct{}, 64),
			frames:   make([]byte, 0, 8192),
			alt:      make([]byte, 0, 8192),
		}
	}

	if err := m.recover(); err != nil {
		return nil, err
	}

	jPath := filepath.Join(m.dir, journalName)
	jf, err := os.OpenFile(jPath, os.O_RDWR|os.O_CREATE|os.O_APPEND, 0o644)
	if err != nil {
		return nil, fmt.Errorf("snapref: open journal: %w", err)
	}
	if err := fsyncFile(jf); err != nil {
		jf.Close()
		return nil, err
	}
	info, err := jf.Stat()
	if err != nil {
		jf.Close()
		return nil, err
	}
	m.journal = jf
	atomic.StoreInt64(&m.jSize, info.Size())

	m.stopped.Add(1)
	go m.flusher()
	return m, nil
}

// CurrentVersion returns the latest in-memory global version.
func (m *Manager) CurrentVersion() uint64 { return m.globalVersion.Load() }

// DurableVersion returns the highest version whose effects are fsynced or in
// a checkpoint.
func (m *Manager) DurableVersion() uint64 { return m.durableVersion.Load() }

// SafeWatermark returns the highest durable reclaim watermark. Data below it
// is permitted to be physically deleted.
func (m *Manager) SafeWatermark() uint64 { return m.safeWatermark.Load() }

// ActiveViews returns a snapshot copy of all live view descriptors.
func (m *Manager) ActiveViews() []ViewInfo {
	out := make([]ViewInfo, 0, 16)
	for _, s := range m.shards {
		s.mu.Lock()
		for id, ver := range s.views {
			out = append(out, ViewInfo{ID: id, Version: ver})
		}
		s.mu.Unlock()
	}
	return out
}

// Stats returns a point-in-time counter snapshot.
func (m *Manager) Stats() Stats {
	active := 0
	for _, s := range m.shards {
		s.mu.Lock()
		active += len(s.views)
		s.mu.Unlock()
	}
	return Stats{
		GlobalVersion:  m.globalVersion.Load(),
		DurableVersion: m.durableVersion.Load(),
		SafeWatermark:  m.safeWatermark.Load(),
		ActiveViews:    active,
		JournalBytes:   atomic.LoadInt64(&m.jSize),
		Registers:      m.cntReg.Load(),
		Releases:       m.cntRel.Load(),
		Advances:       m.cntAdv.Load(),
		Flushes:        m.cntFlush.Load(),
		Checkpoints:    m.cntCkpt.Load(),
		TornFrames:     m.cntTorn.Load(),
	}
}

// Bump atomically advances the global version by one and returns the new
// value. It is the standard commit-version primitive.
func (m *Manager) Bump() (uint64, error) {
	if m.closed.Load() {
		return 0, ErrClosed
	}
	newV := m.globalVersion.Add(1)
	m.appendFixedFrame(m.shards[(newV-1)%m.shardsN], frameAdvance, newV)
	m.cntAdv.Add(1)
	return newV, nil
}

// Advance moves the global version to v, which must be strictly greater than
// the current version.
func (m *Manager) Advance(v uint64) error {
	if m.closed.Load() {
		return ErrClosed
	}
	for {
		cur := m.globalVersion.Load()
		if v <= cur {
			return ErrStaleVersion
		}
		if m.globalVersion.CompareAndSwap(cur, v) {
			m.appendFixedFrame(m.shards[(v-1)%m.shardsN], frameAdvance, v)
			m.cntAdv.Add(1)
			return nil
		}
	}
}

// Register pins a new read-only view at the current global version.
func (m *Manager) Register() (View, error) {
	if m.closed.Load() {
		return View{}, ErrClosed
	}
	ver := m.globalVersion.Load()
	id := m.nextID.Add(1)
	return m.registerLocked(id, ver)
}

// RegisterAt pins a view at an explicit version, which must not exceed the
// current global version.
func (m *Manager) RegisterAt(ver uint64) (View, error) {
	if m.closed.Load() {
		return View{}, ErrClosed
	}
	if ver > m.globalVersion.Load() {
		return View{}, fmt.Errorf("%w: requested version %d > current %d",
			ErrStaleVersion, ver, m.globalVersion.Load())
	}
	id := m.nextID.Add(1)
	return m.registerLocked(id, ver)
}

func (m *Manager) registerLocked(id, ver uint64) (View, error) {
	s := m.shards[id%m.shardsN]
	s.mu.Lock()
	if m.closed.Load() {
		s.mu.Unlock()
		return View{}, ErrClosed
	}
	s.views[id] = ver
	delete(s.released, id) // id is never reused; defensive only
	s.frames = appendRegisterFrame(s.frames, id, ver)
	s.mu.Unlock()
	m.cntReg.Add(1)
	return View{id: id, version: ver, mgr: m}, nil
}

func (m *Manager) release(id uint64) error {
	if m.closed.Load() {
		return ErrClosed
	}
	s := m.shards[id%m.shardsN]
	s.mu.Lock()
	if _, done := s.released[id]; done {
		s.mu.Unlock()
		return ErrReleased
	}
	if _, alive := s.views[id]; !alive {
		// Unknown id: ids are never reused so this is a stale/duplicate view.
		s.mu.Unlock()
		return ErrReleased
	}
	s.released[id] = struct{}{}
	delete(s.views, id)
	s.frames = appendFixedFrame(s.frames, frameRelease, id)
	s.mu.Unlock()
	m.cntRel.Add(1)
	return nil
}
