package taskstate

import (
	"container/heap"
	"fmt"
	"os"
	"path/filepath"
	"sync"
	"sync/atomic"
)

// Store is a persistent task state machine. It is safe for concurrent use by
// multiple goroutines.
type Store struct {
	opts Options
	path string

	// opMu lets Compact and Close stop new mutations while preserving the
	// ability for already-running calls to finish their WAL acknowledgement.
	opMu sync.RWMutex

	mu       sync.Mutex
	cond     *sync.Cond
	idleCond *sync.Cond

	tasks     map[string]*taskRecord
	order     []string
	pending   []string
	pendingAt int
	leases    leaseHeap
	nextToken uint64
	seq       uint64

	cur        *walBatch
	queue      []*walBatch
	writerBusy bool
	failed     error
	closed     bool
	closeErr   error
	writerDone chan struct{}

	file     *os.File
	lockHeld bool
	walBytes atomic.Int64

	snapshotSeq uint64
	recovery    Recovery
}

// Open opens or creates a store at path.
func Open(path string, opts ...Option) (*Store, error) {
	return OpenWithOptions(path, applyOptions(opts))
}

// OpenStore is an alias for Open.
func OpenStore(path string, opts ...Option) (*Store, error) {
	return Open(path, opts...)
}

// New is an alias for Open.
func New(path string, opts ...Option) (*Store, error) {
	return Open(path, opts...)
}

// OpenWithOptions opens or creates a store using an Options value.
func OpenWithOptions(path string, options Options) (*Store, error) {
	if path == "" {
		return nil, fmt.Errorf("%w: empty path", ErrInvalid)
	}
	opts, err := normalizeOptions(options)
	if err != nil {
		return nil, err
	}

	dir := filepath.Dir(path)
	if err := os.MkdirAll(dir, 0o755); err != nil {
		return nil, err
	}
	f, err := os.OpenFile(path, os.O_RDWR|os.O_CREATE, 0o600)
	if err != nil {
		return nil, err
	}
	if err := lockFile(f.Fd()); err != nil {
		_ = f.Close()
		return nil, fmt.Errorf("%w: %v", ErrLocked, err)
	}

	s := &Store{
		opts:       opts,
		path:       path,
		tasks:      make(map[string]*taskRecord),
		writerDone: make(chan struct{}),
		file:       f,
		lockHeld:   true,
	}
	s.cond = sync.NewCond(&s.mu)
	s.idleCond = sync.NewCond(&s.mu)

	if err := s.initialize(); err != nil {
		_ = unlockFile(f.Fd())
		_ = f.Close()
		return nil, err
	}
	go s.walWriter()
	return s, nil
}

func (s *Store) initialize() error {
	info, err := s.file.Stat()
	if err != nil {
		return err
	}
	if info.Size() == 0 {
		if err := s.writeHeader(0); err != nil {
			return err
		}
		if err := syncData(s.file); err != nil {
			return err
		}
		if err := syncDir(s.path); err != nil {
			return err
		}
		info, err = s.file.Stat()
		if err != nil {
			return err
		}
	} else if info.Size() < walHeaderSize {
		return fmt.Errorf("%w: incomplete WAL header", ErrCorrupt)
	}

	var hdr [walHeaderSize]byte
	if _, err := s.file.ReadAt(hdr[:], 0); err != nil {
		return err
	}
	if string(hdr[:8]) != string(walMagic[:]) {
		return fmt.Errorf("%w: bad WAL magic", ErrCorrupt)
	}
	baseSeq := leUint64(hdr[8:16])

	snapSeq, snapRecords, err := loadSnapshot(s.path)
	if err != nil {
		return err
	}
	if baseSeq != 0 && snapSeq == 0 && len(snapRecords) == 0 {
		return fmt.Errorf("%w: WAL starts at sequence %d but snapshot is missing", ErrCorrupt, baseSeq)
	}
	if snapSeq < baseSeq && snapSeq != 0 {
		return fmt.Errorf("%w: snapshot sequence %d precedes WAL base %d", ErrCorrupt, snapSeq, baseSeq)
	}

	for _, tr := range snapRecords {
		if _, exists := s.tasks[tr.id]; exists {
			return fmt.Errorf("%w: duplicate task %q in snapshot", ErrCorrupt, tr.id)
		}
		s.tasks[tr.id] = tr
		s.order = append(s.order, tr.id)
		if tr.token > s.nextToken {
			s.nextToken = tr.token
		}
	}
	s.snapshotSeq = snapSeq
	if snapSeq > s.seq {
		s.seq = snapSeq
	}
	if baseSeq > s.seq {
		s.seq = baseSeq
	}

	validEnd, lastSeq, replayed, err := s.replay(baseSeq, snapSeq)
	if err != nil {
		return err
	}
	if lastSeq > s.seq {
		s.seq = lastSeq
	}
	s.rebuildIndexesLocked()

	size := info.Size()
	if validEnd < size {
		if err := s.file.Truncate(validEnd); err != nil {
			return err
		}
		if err := syncData(s.file); err != nil {
			return err
		}
		size = validEnd
	}
	if _, err := s.file.Seek(validEnd, 0); err != nil {
		return err
	}
	s.walBytes.Store(size)
	s.recovery = Recovery{
		Replayed:       replayed,
		TruncatedBytes: info.Size() - validEnd,
		SnapshotSeq:    snapSeq,
		BaseSeq:        baseSeq,
		LastSeq:        s.seq,
	}
	return nil
}

func (s *Store) writeHeader(baseSeq uint64) error {
	var hdr [walHeaderSize]byte
	copy(hdr[0:8], walMagic[:])
	putUint64(hdr[8:16], baseSeq)
	if _, err := s.file.WriteAt(hdr[:], 0); err != nil {
		return err
	}
	return nil
}

func syncDir(path string) error {
	d, err := os.Open(filepath.Dir(path))
	if err != nil {
		return err
	}
	err = d.Sync()
	closeErr := d.Close()
	if err != nil {
		return err
	}
	return closeErr
}

func (s *Store) rebuildIndexesLocked() {
	s.pending = s.pending[:0]
	s.pendingAt = 0
	s.leases = s.leases[:0]
	for _, id := range s.order {
		tr := s.tasks[id]
		if tr == nil {
			continue
		}
		switch tr.state {
		case StatePending:
			tr.queued = true
			s.pending = append(s.pending, id)
		case StateLeased:
			tr.queued = false
			heap.Push(&s.leases, leaseEntry{id: id, token: tr.token, expires: tr.expiresAt})
		default:
			tr.queued = false
		}
	}
}

// Recovery returns the recovery report produced by Open.
func (s *Store) Recovery() Recovery {
	s.mu.Lock()
	defer s.mu.Unlock()
	return s.recovery
}

// Close flushes all queued records, releases the WAL and closes the store.
// It is safe to call Close more than once.
func (s *Store) Close() error {
	s.opMu.Lock()
	defer s.opMu.Unlock()

	s.mu.Lock()
	if s.closed {
		err := s.closeErr
		s.mu.Unlock()
		return err
	}
	s.closed = true
	s.sealLocked()
	s.cond.Broadcast()
	s.mu.Unlock()

	<-s.writerDone

	s.mu.Lock()
	err := s.failed
	s.mu.Unlock()
	if err == nil {
		err = syncData(s.file)
	}
	if s.lockHeld {
		if unlockErr := unlockFile(s.file.Fd()); err == nil {
			err = unlockErr
		}
		s.lockHeld = false
	}
	if closeErr := s.file.Close(); err == nil {
		err = closeErr
	}

	s.mu.Lock()
	s.closeErr = err
	s.mu.Unlock()
	return err
}

func (s *Store) now() int64 {
	return s.opts.Clock().UnixNano()
}

func (s *Store) ensureOpenLocked() error {
	if s.closed {
		return ErrClosed
	}
	if s.failed != nil {
		return s.failed
	}
	return nil
}

func (s *Store) pushLeaseLocked(tr *taskRecord) {
	heap.Push(&s.leases, leaseEntry{id: tr.id, token: tr.token, expires: tr.expiresAt})
}

func (s *Store) takePendingLocked() *taskRecord {
	for s.pendingAt < len(s.pending) {
		id := s.pending[s.pendingAt]
		s.pending[s.pendingAt] = ""
		s.pendingAt++
		tr := s.tasks[id]
		if tr == nil || tr.state != StatePending || !tr.queued {
			continue
		}
		tr.queued = false
		s.compactPendingLocked()
		return tr
	}
	s.compactPendingLocked()
	return nil
}

func (s *Store) compactPendingLocked() {
	if s.pendingAt > 1024 && s.pendingAt*2 >= len(s.pending) {
		s.pending = append(s.pending[:0], s.pending[s.pendingAt:]...)
		s.pendingAt = 0
	}
}

func (s *Store) takeExpiredLocked(now int64) *taskRecord {
	for len(s.leases) != 0 {
		e := s.leases[0]
		tr := s.tasks[e.id]
		if tr == nil || tr.state != StateLeased || tr.token != e.token || tr.expiresAt != e.expires {
			heap.Pop(&s.leases)
			continue
		}
		if now < e.expires {
			return nil
		}
		heap.Pop(&s.leases)
		return tr
	}
	return nil
}

func (s *Store) enqueueLocked(tr *taskRecord) {
	if tr.queued {
		return
	}
	tr.queued = true
	s.pending = append(s.pending, tr.id)
	s.compactPendingLocked()
}

func (s *Store) maybeCompactLeaseHeapLocked() {
	if len(s.leases) <= 2*len(s.tasks)+1024 {
		return
	}
	s.leases = s.leases[:0]
	for _, tr := range s.tasks {
		if tr.state == StateLeased {
			s.leases = append(s.leases, leaseEntry{id: tr.id, token: tr.token, expires: tr.expiresAt})
		}
	}
	heap.Init(&s.leases)
}

func leUint64(b []byte) uint64 {
	return uint64(b[0]) | uint64(b[1])<<8 | uint64(b[2])<<16 | uint64(b[3])<<24 |
		uint64(b[4])<<32 | uint64(b[5])<<40 | uint64(b[6])<<48 | uint64(b[7])<<56
}

func putUint64(b []byte, v uint64) {
	b[0] = byte(v)
	b[1] = byte(v >> 8)
	b[2] = byte(v >> 16)
	b[3] = byte(v >> 24)
	b[4] = byte(v >> 32)
	b[5] = byte(v >> 40)
	b[6] = byte(v >> 48)
	b[7] = byte(v >> 56)
}
