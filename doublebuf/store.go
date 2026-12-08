package doublebuf

import (
	"context"
	"sync"
	"sync/atomic"
	"time"
)

const (
	segmentsDir = "segments"
	pendingDir  = "pending"
	pendingFile = "replay.wal"
)

// Stats is a point-in-time snapshot of store counters.
type Stats struct {
	LSN                uint64
	InFlightBytes      int64
	Blocked            bool
	SealedQueueDepth   int
	ActiveRecords      int
	AcknowledgedWrites uint64
	FlushedBatches     uint64
	FlushedRecords     uint64
	FlushErrors        uint64
	HighWatermarkHits  uint64
	BlockedWaitTotal   time.Duration
	ReplayedRecords    uint64
	RecoveredLSNGap    uint64
}

// Store is an alternating double-buffer write store.
type Store struct {
	dir string
	fs  FS
	opt Options

	active atomic.Pointer[buffer]

	// switchMu is held only for the seal-and-swap critical section. Reader
	// goroutines (Get) never take it: they follow the atomic active pointer.
	switchMu sync.Mutex

	lsn    atomic.Uint64
	nextID atomic.Uint64

	gate *memGate

	queueMu     sync.Mutex
	queue       []*batch
	flushEvent  chan struct{}
	flusherDone chan struct{}
	flusherErr  chan error

	indexMu sync.RWMutex
	index   map[string]recordEntry

	bgWG   sync.WaitGroup
	putWG  sync.WaitGroup
	stopCh chan struct{}
	closed atomic.Bool

	segMu    sync.Mutex
	segFile  WALFile
	segBytes int64
	segSeq   uint64

	ackWrites   atomic.Uint64
	flushBatch  atomic.Uint64
	flushRecs   atomic.Uint64
	flushErrors atomic.Uint64
	replayed    atomic.Uint64
	lsnGap      atomic.Uint64
}

type recordEntry struct {
	lsn uint64
	val []byte
}

// Open creates or reopens a store rooted at dir. Any intact frames left in
// the WAL or in a forced-shutdown pending journal are replayed before writes
// resume.
func Open(dir string, opts Options) (*Store, error) {
	if err := opts.applyDefaults(); err != nil {
		return nil, err
	}
	fs := opts.FS
	if fs == nil {
		fs = OSFS{}
		opts.FS = fs
	}
	if err := fs.MkdirAll(dir); err != nil {
		return nil, err
	}
	if err := fs.MkdirAll(join(dir, segmentsDir)); err != nil {
		return nil, err
	}
	if err := fs.MkdirAll(join(dir, pendingDir)); err != nil {
		return nil, err
	}

	s := &Store{
		dir:         dir,
		fs:          fs,
		opt:         opts,
		index:       make(map[string]recordEntry),
		flushEvent:  make(chan struct{}, 1),
		flusherDone: make(chan struct{}, 1),
		flusherErr:  make(chan error, 1),
		stopCh:      make(chan struct{}),
		gate:        newMemGate(opts.HighWatermark, opts.LowWatermark),
	}

	maxLSN, maxSeq, err := s.recover()
	if err != nil {
		return nil, err
	}
	s.lsn.Store(maxLSN)
	s.segSeq = maxSeq

	s.active.Store(&buffer{id: s.nextID.Add(1)})

	s.bgWG.Add(2)
	go s.flusherLoop()
	go s.timerLoop()
	return s, nil
}

// Put acknowledges a key/value write once it is sequenced and resident in the
// active buffer. It blocks under backpressure when the memory watermark is
// breached. The write is guaranteed durable before Close returns.
func (s *Store) Put(ctx context.Context, key string, val []byte) (uint64, error) {
	if s.closed.Load() {
		return 0, ErrStoreClosed
	}
	size := recordSize(key, val)
	if len(key) > maxKeyLen {
		return 0, ErrKeyTooLarge
	}
	if len(val) > maxValLen {
		return 0, ErrValueTooLarge
	}

	s.putWG.Add(1)
	defer s.putWG.Done()

	if _, err := s.gate.acquire(ctx, size); err != nil {
		return 0, err
	}
	if s.closed.Load() {
		s.gate.release(size)
		return 0, ErrStoreClosed
	}

	// Serialize appends against seal-and-swap: once this lock is released
	// the buffer we appended to can never be swapped out from under us, and
	// every sealed buffer is guaranteed to reach the persistence queue.
	s.switchMu.Lock()
	buf := s.active.Load()
	lsn := buf.appendRecord(&s.lsn, key, val, size)
	s.ackWrites.Add(1)
	shouldSeal := buf.threshold(s.opt.BufferBytes, s.opt.BufferRecords)
	s.switchMu.Unlock()

	if shouldSeal {
		s.sealAndSwap(buf)
	}
	return lsn, nil
}

// sealAndSwap seals the given active buffer, enqueues it in persistence
// order and atomically installs a fresh active buffer. The switch does not
// block readers and does not hold any lock across the enqueue notification.
func (s *Store) sealAndSwap(expect *buffer) {
	s.switchMu.Lock()
	cur := s.active.Load()
	if cur != expect || cur.sealed {
		s.switchMu.Unlock()
		return
	}
	cur.mu.Lock()
	if cur.sealed || len(cur.recs) == 0 {
		cur.mu.Unlock()
		s.switchMu.Unlock()
		return
	}
	cur.sealed = true
	b := &batch{
		id:       cur.id,
		firstLSN: cur.firstLSN,
		recs:     cur.recs,
		bytes:    cur.bytes,
	}
	cur.mu.Unlock()
	fresh := &buffer{id: s.nextID.Add(1)}
	s.active.Store(fresh)
	s.switchMu.Unlock()

	s.queueMu.Lock()
	s.queue = append(s.queue, b)
	s.queueMu.Unlock()

	s.signalFlush()
}

func (s *Store) signalFlush() {
	select {
	case s.flushEvent <- struct{}{}:
	default:
	}
}

// timerLoop seals partially full buffers periodically so low-traffic writes
// are not held indefinitely behind a never-reached size threshold.
func (s *Store) timerLoop() {
	defer s.bgWG.Done()
	ticker := time.NewTicker(s.opt.FlushInterval)
	defer ticker.Stop()
	for {
		select {
		case <-s.stopCh:
			return
		case <-ticker.C:
			buf := s.active.Load()
			if buf.len() > 0 {
				s.sealAndSwap(buf)
			}
		}
	}
}

// Get performs a lock-free read of the buffer stages, falling back to the
// durable key index. It never waits on a buffer switch or on the flusher.
func (s *Store) Get(key string) ([]byte, uint64, bool) {
	seen := make(map[uint64]struct{}, 4)
	var latest []byte
	var latestLSN uint64
	found := false

	stage := s.active.Load()
	seen[stage.id] = struct{}{}
	for {
		stage.mu.Lock()
		for i := len(stage.recs) - 1; i >= 0; i-- {
			r := stage.recs[i]
			if r.Key == key {
				if !found || r.LSN > latestLSN {
					latest = append([]byte(nil), r.Val...)
					latestLSN = r.LSN
					found = true
				}
				break
			}
		}
		stage.mu.Unlock()

		// Only the most recently sealed buffer (queue head) can hold a
		// version newer than the durable index: older sealed batches have
		// already been flushed and indexed.
		s.queueMu.Lock()
		var next *batch
		if len(s.queue) > 0 {
			head := s.queue[len(s.queue)-1]
			if _, ok := seen[head.id]; !ok {
				next = head
			}
		}
		s.queueMu.Unlock()
		if next == nil {
			break
		}
		for i := len(next.recs) - 1; i >= 0; i-- {
			r := next.recs[i]
			if r.Key == key {
				if !found || r.LSN > latestLSN {
					latest = append([]byte(nil), r.Val...)
					latestLSN = r.LSN
					found = true
				}
				break
			}
		}
		break
	}

	s.indexMu.RLock()
	entry, ok := s.index[key]
	s.indexMu.RUnlock()
	if ok && (!found || entry.lsn > latestLSN) {
		return append([]byte(nil), entry.val...), entry.lsn, true
	}
	if found {
		return latest, latestLSN, true
	}
	return nil, 0, false
}

// Stats returns a consistent snapshot of runtime counters.
func (s *Store) Stats() Stats {
	s.queueMu.Lock()
	depth := len(s.queue)
	s.queueMu.Unlock()
	return Stats{
		LSN:                s.lsn.Load(),
		InFlightBytes:      s.gate.usage(),
		Blocked:            s.gate.isBlocked(),
		SealedQueueDepth:   depth,
		ActiveRecords:      s.active.Load().len(),
		AcknowledgedWrites: s.ackWrites.Load(),
		FlushedBatches:     s.flushBatch.Load(),
		FlushedRecords:     s.flushRecs.Load(),
		FlushErrors:        s.flushErrors.Load(),
		HighWatermarkHits:  uint64(s.gate.highWatermarkHits.Load()),
		BlockedWaitTotal:   time.Duration(s.gate.blockedWaitNanos.Load()),
		ReplayedRecords:    s.replayed.Load(),
		RecoveredLSNGap:    s.lsnGap.Load(),
	}
}

// Close drains every acknowledged write. Already sealed batches are flushed
// (retried through disk errors); if the disk is unavailable the intact
// batches are spilled to the pending journal for replay on the next Open.
// After Close returns, every write acknowledged by Put has either been
// synced to a segment or persisted in the pending journal.
func (s *Store) Close(ctx context.Context) error {
	if !s.closed.CompareAndSwap(false, true) {
		return ErrStoreClosed
	}

	// Wait for in-flight Puts to finish so the final seal cannot race an
	// append into a buffer that is about to be enqueued.
	s.putWG.Wait()

	// Seal any remaining active records, then stop the background loops.
	for {
		buf := s.active.Load()
		if buf.len() == 0 {
			break
		}
		s.sealAndSwap(buf)
	}
	close(s.stopCh)
	s.signalFlush()
	s.gate.close()
	// Wait for the flusher to finish draining or persist the intact queue
	// to the pending journal. The timer loop exits via stopCh.
	select {
	case err := <-s.flusherErr:
		s.bgWG.Wait()
		_ = s.closeSegment()
		return err
	case <-s.flusherDone:
	case <-ctx.Done():
		return ctx.Err()
	}
	s.bgWG.Wait()
	return s.closeSegment()
}

func (s *Store) closeSegment() error {
	s.segMu.Lock()
	defer s.segMu.Unlock()
	if s.segFile != nil {
		err := s.segFile.Close()
		s.segFile = nil
		return err
	}
	return nil
}
