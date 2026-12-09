package segreg

import (
	"errors"
	"io"
	"os"
	"sync"
	"sync/atomic"
)

// ID is the unique, immutable identifier of a physical segment.
type ID uint64

// Segment states.
const (
	stateActive  = 1
	stateRetired = 2
	stateClosed  = 3
)

var (
	// ErrClosed is returned when the registry has been closed.
	ErrClosed = errors.New("segreg: registry closed")
	// ErrViewReleased is returned when a released view is used.
	ErrViewReleased = errors.New("segreg: view already released")
	// ErrSegmentRetired is returned by read paths after a segment's physical
	// file has been reaped. Pinned views never reach this state.
	ErrSegmentRetired = errors.New("segreg: segment retired and reaped")
	// ErrViewActive is returned when closing a registry that still has views.
	ErrViewActive = errors.New("segreg: cannot close registry while views are active")
	// ErrNotFound is returned when an operation references an unknown segment.
	ErrNotFound = errors.New("segreg: segment not found")
)

// Segment is a physical on-disk segment backed by an open file descriptor.
//
// A Segment is reference counted. Views acquire references and release them
// when the view ends. Retirement never closes a segment that still has
// references; the deferred reaper waits for both the reference count to drain
// and the view generation water mark to advance.
type Segment struct {
	id        ID
	gen       uint64 // generation at which the segment became visible
	retireGen uint64 // generation at which it was retired, 0 while active
	path      string

	mu     sync.RWMutex
	file   *os.File
	size   int64
	state  int
	refcnt int64 // atomic, logical references held by live views
}

// ID returns the segment identifier.
func (s *Segment) ID() ID { return s.id }

// Generation returns the view generation in which the segment became visible.
func (s *Segment) Generation() uint64 { return s.gen }

// Path returns the on-disk path of the segment file.
func (s *Segment) Path() string { return s.path }

// Size returns the current logical size of the segment.
func (s *Segment) Size() int64 {
	s.mu.RLock()
	defer s.mu.RUnlock()
	return s.size
}

// Retired reports whether the segment has left the active set.
func (s *Segment) Retired() bool {
	s.mu.RLock()
	defer s.mu.RUnlock()
	return s.state != stateActive
}

// RefCount returns the number of live view references pinning the segment.
func (s *Segment) RefCount() int64 { return atomic.LoadInt64(&s.refcnt) }

// ReadAt reads from the physical segment. It is safe for concurrent use and
// keeps working as long as some view pins the segment, regardless of merges.
func (s *Segment) ReadAt(p []byte, off int64) (int, error) {
	s.mu.RLock()
	file := s.file
	state := s.state
	s.mu.RUnlock()
	if state == stateClosed || file == nil {
		return 0, ErrSegmentRetired
	}
	n, err := file.ReadAt(p, off)
	if err == io.EOF && n > 0 {
		return n, io.EOF
	}
	return n, err
}

// addRef atomically acquires a reference. It fails once the segment is closed.
func (s *Segment) addRef() bool {
	for {
		refs := atomic.LoadInt64(&s.refcnt)
		if refs < 0 {
			return false
		}
		if atomic.CompareAndSwapInt64(&s.refcnt, refs, refs+1) {
			return true
		}
	}
}

func (s *Segment) release() {
	atomic.AddInt64(&s.refcnt, -1)
}

// closeLocked closes the descriptor and marks the segment reaped. The caller
// must guarantee no references remain.
func (s *Segment) closeLocked() error {
	s.mu.Lock()
	defer s.mu.Unlock()
	if s.state == stateClosed {
		return nil
	}
	var err error
	if s.file != nil {
		err = s.file.Close()
		s.file = nil
	}
	s.state = stateClosed
	atomic.StoreInt64(&s.refcnt, -1)
	return err
}

// Stats summarizes registry counters, all monotonically collected.
type Stats struct {
	Generation      uint64 // current view generation
	ActiveSegments  int    // segments visible to new views
	RetiredSegments int    // segments waiting for physical reclamation
	ReapedSegments  int64  // segments closed and unlinked by the reaper
	OrphansSwept    int64  // orphan files removed during reconciliation
	MissingSegments int64  // manifest entries whose files were absent at open
	BytesReclaimed  int64  // bytes removed by reaper and orphan sweep
	ActiveViews     int    // currently live views
	OpenDescriptors int    // file descriptors owned by the registry
}
