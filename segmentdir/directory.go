package segmentdir

import (
	"errors"
	"fmt"
	"os"
	"path/filepath"
	"sync"
	"sync/atomic"
	"time"
)

// segState tracks the lifecycle of one segment.
type segState uint32

const (
	stateActive   segState = 0 // member of the ordered active key space
	stateObsolete segState = 1 // removed from active set, awaiting reclaim
	stateReaped   segState = 2 // storage reclaimed, entry still retained for open snapshots
)

// segEntry is the internal bookkeeping for one segment.
type segEntry struct {
	seg   Segment
	state atomic.Uint32
	refs  atomic.Int64 // number of live snapshots holding this segment
}

// Directory is a persistent, concurrency-safe directory of immutable
// segments. The zero value is not usable; create one with Open.
type Directory struct {
	root string
	cfg  Config
	j    *journal
	now  func() time.Time

	mu     sync.RWMutex
	closed bool
	// entries holds every segment that is active or still referenced.
	entries map[uint64]*segEntry
	// active is the active segment ids ordered by MinKey; their key ranges are
	// pairwise disjoint.
	active []uint64
	nextID uint64
	gen    uint64

	// reclaim queue: ids in stateObsolete with zero references.
	reclaimMu    sync.Mutex
	reclaimQ     []uint64
	reclaimWake  chan struct{}
	reclaimRun   sync.Mutex
	checkpointMu sync.Mutex

	stopOnce sync.Once
	stopCh   chan struct{}
	doneCh   chan struct{}
}

// Open opens (or creates) a persistent directory in dir, creating the folder
// if needed. Any torn manifest tail from a previous crash is repaired and any
// orphaned segment files are scheduled for reclamation.
func Open(dir string, cfg Config) (*Directory, error) {
	if err := os.MkdirAll(dir, 0o700); err != nil {
		return nil, fmt.Errorf("segmentdir: create root: %w", err)
	}
	if cfg.SyncInterval == 0 && !cfg.SyncAlways {
		cfg.SyncInterval = time.Second
	}
	if !cfg.NoReclaim && cfg.Reclaim == nil {
		cfg.Reclaim = defaultReclaim(dir)
	}

	// A manifest.tmp left behind means a previous Checkpoint crashed before
	// the atomic rename; the committed manifest.dat is unaffected, so the
	// orphan temp file is safe to remove.
	if err := os.Remove(filepath.Join(dir, manifestTmp)); err != nil &&
		!errors.Is(err, os.ErrNotExist) {
		return nil, fmt.Errorf("segmentdir: remove stale checkpoint temp: %w", err)
	}

	j, err := openJournal(dir)
	if err != nil {
		return nil, fmt.Errorf("segmentdir: open manifest: %w", err)
	}
	res, err := replay(j)
	if err != nil {
		j.close()
		return nil, err
	}
	if res.hadTorn {
		if err := os.Truncate(filepath.Join(dir, manifestName), res.goodOffset); err != nil {
			j.close()
			return nil, fmt.Errorf("segmentdir: repair torn tail: %w", err)
		}
		j.mu.Lock()
		j.off = res.goodOffset
		j.mu.Unlock()
	}

	d := &Directory{
		root:        dir,
		cfg:         cfg,
		j:           j,
		now:         time.Now,
		entries:     make(map[uint64]*segEntry, len(res.registered)),
		active:      res.active,
		nextID:      res.nextID,
		gen:         res.gen,
		reclaimWake: make(chan struct{}, 1),
		stopCh:      make(chan struct{}),
		doneCh:      make(chan struct{}),
	}
	for id, seg := range res.registered {
		d.entries[id] = &segEntry{seg: seg}
	}
	activeSet := make(map[uint64]struct{}, len(res.active))
	for _, id := range res.active {
		activeSet[id] = struct{}{}
	}
	for id, e := range d.entries {
		if _, ok := activeSet[id]; !ok {
			e.state.Store(uint32(stateObsolete))
			d.enqueueReclaim(id)
		}
	}

	go d.syncerLoop()
	go d.reclaimLoop()
	return d, nil
}

func defaultReclaim(dir string) ReclaimFunc {
	return func(file string) error {
		if file == "" {
			return nil
		}
		err := os.Remove(filepath.Join(dir, file))
		if errors.Is(err, os.ErrNotExist) {
			return nil
		}
		return err
	}
}
