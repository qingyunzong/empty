package segreg

import (
	"context"
	"os"
	"path/filepath"
	"sort"
	"sync"
	"sync/atomic"
	"time"
)

const (
	manifestName = "MANIFEST"
	journalName  = "RETIRE.log"
	segPrefix    = "seg-"
	segSuffix    = ".log"
)

// Options tunes a registry.
type Options struct {
	// ReaperInterval, when positive, starts a background goroutine that polls
	// the retirement queue. Reaping is also triggered immediately after every
	// merge and view release, so a large interval only adds latency.
	ReaperInterval time.Duration
}

// Registry owns the active segment table, the generation counter and the
// deferred physical retirement queue for one on-disk store directory.
type Registry struct {
	dir string

	mu        sync.Mutex
	segments  map[ID]*Segment // all tracked segments, active and retired
	activeIDs []ID            // sorted active segment ids, the current snapshot
	nextID    ID

	generation uint64 // atomic; bumped on every topology change
	viewGens   map[uint64]int

	retired []*retireEntry // min-heap keyed by retire generation

	closed      bool
	activeViews int

	journalMu sync.Mutex
	journal   *os.File

	stats reaperStats

	reaperWake chan struct{}
	cancel     context.CancelFunc
	reaperDone sync.WaitGroup

	// closeNoReap skips draining the retirement queue on Close, simulating a
	// process crash that leaves pending deletes on disk. Test only.
	closeNoReap bool
}

type reaperStats struct {
	reaped  int64
	orphan  int64
	missing int64
	bytes   int64
}

// View is an immutable, generation-stamped snapshot of the active segments.
// It pins every segment it references; merged-away segments stay physically
// open and readable until the view is released.
type View struct {
	registry *Registry
	gen      uint64
	segments []*Segment
	released atomic.Bool
}

// Generation returns the generation at which the view was acquired.
func (v *View) Generation() uint64 { return v.gen }

// Segments returns the segments visible in the view, in id order. The
// returned slice must not be modified and remains valid until Release.
func (v *View) Segments() ([]*Segment, error) {
	if v.released.Load() {
		return nil, ErrViewReleased
	}
	return v.segments, nil
}

// Release unpins the view's segments and makes its generation eligible for
// the retirement water mark. It is idempotent.
func (v *View) Release() {
	if !v.released.CompareAndSwap(false, true) {
		return
	}
	v.registry.releaseView(v)
}

// Open opens or creates a store directory and reconciles it with the manifest
// and retirement journal before returning.
func Open(dir string, opts Options) (*Registry, error) {
	if err := os.MkdirAll(dir, 0o755); err != nil {
		return nil, err
	}
	report, err := reconcileOpen(dir)
	if err != nil {
		return nil, err
	}

	journalPath := filepath.Join(dir, journalName)
	journal, err := os.OpenFile(journalPath, os.O_CREATE|os.O_RDWR|os.O_APPEND, 0o644)
	if err != nil {
		return nil, err
	}

	r := &Registry{
		dir:        dir,
		segments:   make(map[ID]*Segment),
		viewGens:   make(map[uint64]int),
		journal:    journal,
		reaperWake: make(chan struct{}, 1),
	}
	r.stats.orphan = int64(len(report.OrphansRemoved))
	r.stats.missing = int64(len(report.Missing))
	r.stats.bytes = report.BytesReclaimed

	var maxID ID
	for _, id := range report.Live {
		path := segmentPath(dir, id)
		f, err := os.OpenFile(path, os.O_RDWR, 0o644)
		if err != nil {
			_ = journal.Close()
			return nil, err
		}
		fi, err := f.Stat()
		if err != nil {
			_ = f.Close()
			_ = journal.Close()
			return nil, err
		}
		seg := &Segment{
			id:    id,
			gen:   1,
			path:  path,
			file:  f,
			size:  fi.Size(),
			state: stateActive,
		}
		r.segments[id] = seg
		r.activeIDs = append(r.activeIDs, id)
		if id > maxID {
			maxID = id
		}
	}
	sort.Slice(r.activeIDs, func(i, j int) bool { return r.activeIDs[i] < r.activeIDs[j] })
	r.nextID = maxID
	atomic.StoreUint64(&r.generation, 1)

	for _, rec := range report.pendingRecords {
		path := segmentPath(r.dir, rec.ID)
		f, err := os.OpenFile(path, os.O_RDWR, 0o644)
		if err != nil {
			if os.IsNotExist(err) {
				continue
			}
			_ = journal.Close()
			return nil, err
		}
		fi, err := f.Stat()
		if err != nil {
			_ = f.Close()
			_ = journal.Close()
			return nil, err
		}
		seg := &Segment{
			id:        rec.ID,
			gen:       1,
			retireGen: rec.Generation,
			path:      path,
			file:      f,
			size:      fi.Size(),
			state:     stateRetired,
		}
		r.segments[rec.ID] = seg
		r.retired = append(r.retired, &retireEntry{id: rec.ID, gen: rec.Generation, seg: seg})
		if rec.ID > r.nextID {
			r.nextID = rec.ID
		}
	}

	if opts.ReaperInterval > 0 {
		ctx, cancel := context.WithCancel(context.Background())
		r.cancel = cancel
		r.reaperDone.Add(1)
		go r.reaperLoop(ctx, opts.ReaperInterval)
	}

	// Journaled pending deletes stay in the queue: they are reclaimed by the
	// background reaper or an explicit Reap, never implicitly at open time.
	return r, nil
}

// Dir returns the store directory.
func (r *Registry) Dir() string { return r.dir }

// AcquireView takes an atomic snapshot of the active segment table at a fresh
// generation and pins all segments in it. The view must be released exactly
// once (Release is idempotent).
func (r *Registry) AcquireView() (*View, error) {
	r.mu.Lock()
	if r.closed {
		r.mu.Unlock()
		return nil, ErrClosed
	}
	gen := atomic.AddUint64(&r.generation, 1)
	segs := make([]*Segment, 0, len(r.activeIDs))
	for _, id := range r.activeIDs {
		seg := r.segments[id]
		if !seg.addRef() {
			r.mu.Unlock()
			return nil, ErrSegmentRetired
		}
		segs = append(segs, seg)
	}
	r.viewGens[gen]++
	r.activeViews++
	r.mu.Unlock()

	return &View{registry: r, gen: gen, segments: segs}, nil
}

func (r *Registry) releaseView(v *View) {
	r.mu.Lock()
	r.activeViews--
	if n := r.viewGens[v.gen] - 1; n <= 0 {
		delete(r.viewGens, v.gen)
	} else {
		r.viewGens[v.gen] = n
	}
	for _, seg := range v.segments {
		seg.release()
	}
	r.mu.Unlock()
	v.segments = nil
	r.kickReaper()
}

// minViewGenLocked returns the smallest generation of any live view, or 0
// when no view is active. A segment retired at generation g is safe to reap
// once g < this water mark: no live view can observe it.
func (r *Registry) minViewGenLocked() uint64 {
	var min uint64
	for gen := range r.viewGens {
		if min == 0 || gen < min {
			min = gen
		}
	}
	return min
}

// Close drains the retirement queue as far as possible and closes every
// descriptor still owned by the registry. It fails while views are live so
// that in-flight reads can never hit a closed descriptor.
func (r *Registry) Close() error {
	r.mu.Lock()
	if r.closed {
		r.mu.Unlock()
		return ErrClosed
	}
	if r.activeViews > 0 {
		r.mu.Unlock()
		return ErrViewActive
	}
	r.closed = true
	if r.cancel != nil {
		r.cancel()
	}
	r.mu.Unlock()

	if r.cancel != nil {
		r.reaperDone.Wait()
	}

	var firstErr error
	if !r.closeNoReap {
		r.reap()
	}

	r.mu.Lock()
	for _, seg := range r.segments {
		if r.closeNoReap {
			seg.mu.RLock()
			skip := seg.state == stateRetired
			seg.mu.RUnlock()
			if skip {
				continue
			}
		}
		if err := seg.closeLocked(); err != nil && firstErr == nil {
			firstErr = err
		}
	}
	journal := r.journal
	r.journal = nil
	r.mu.Unlock()

	if journal != nil {
		if err := journal.Close(); err != nil && firstErr == nil {
			firstErr = err
		}
	}
	return firstErr
}

// Stats returns a point-in-time snapshot of registry counters.
func (r *Registry) Stats() Stats {
	r.mu.Lock()
	defer r.mu.Unlock()
	open := 0
	for _, seg := range r.segments {
		seg.mu.RLock()
		if seg.state != stateClosed {
			open++
		}
		seg.mu.RUnlock()
	}
	return Stats{
		Generation:      atomic.LoadUint64(&r.generation),
		ActiveSegments:  len(r.activeIDs),
		RetiredSegments: len(r.retired),
		ReapedSegments:  atomic.LoadInt64(&r.stats.reaped),
		OrphansSwept:    atomic.LoadInt64(&r.stats.orphan),
		MissingSegments: atomic.LoadInt64(&r.stats.missing),
		BytesReclaimed:  atomic.LoadInt64(&r.stats.bytes),
		ActiveViews:     r.activeViews,
		OpenDescriptors: open + 1, // +1 for the retirement journal
	}
}

func (r *Registry) kickReaper() {
	select {
	case r.reaperWake <- struct{}{}:
	default:
	}
}

func (r *Registry) reaperLoop(ctx context.Context, interval time.Duration) {
	defer r.reaperDone.Done()
	ticker := time.NewTicker(interval)
	defer ticker.Stop()
	for {
		select {
		case <-ctx.Done():
			return
		case <-ticker.C:
		case <-r.reaperWake:
		}
		r.reap()
	}
}
