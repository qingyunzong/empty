package connledger

import (
	"os"
	"path/filepath"
	"sync"
	"sync/atomic"
)

type shardStats struct {
	rejected    atomic.Uint64
	duplicates  atomic.Uint64
	ops         atomic.Uint64
	kicked      atomic.Uint64
	compactions atomic.Uint64
}

type tenantState struct {
	limit uint64
	conns map[string]struct{}
}

func newTenantState() *tenantState {
	return &tenantState{conns: make(map[string]struct{})}
}

// shard owns one tenant hash range, its in-memory state and its WAL files.
// All field access happens under mu (stats counters use atomics for lock-free
// aggregation).
type shard struct {
	id  int
	dir string
	cfg Config

	mu      sync.Mutex
	tenants map[string]*tenantState

	f        *os.File // current append segment
	segSeq   uint64   // sequence number of f
	segSize  int64    // bytes written to f
	walBytes int64    // bytes across all live segments

	buf     []byte // frames buffered in memory, not yet written to f
	scratch []byte // reusable frame builder
	dirty   bool

	compacting bool
	compactWg  sync.WaitGroup

	stats shardStats
}

func (s *shard) segmentPath(seq uint64) string {
	return filepath.Join(s.dir, segmentFile(s.id, seq))
}

func (s *shard) snapshotPath() string {
	return filepath.Join(s.dir, snapshotFile(s.id))
}

// writeConn appends an acquire/release/kick frame. Caller holds s.mu.
func (s *shard) writeConn(op byte, tenant, connID string) error {
	s.scratch = frameConn(s.scratch, op, tenant, connID)
	return s.append(s.scratch)
}

// writeLimit appends a limit frame. Caller holds s.mu.
func (s *shard) writeLimit(tenant string, limit uint64) error {
	s.scratch = frameLimit(s.scratch, tenant, limit)
	return s.append(s.scratch)
}

// append buffers a framed record, coalescing many small records into one write
// syscall. The buffer is flushed when it fills or when the durability policy
// requires it. Caller holds s.mu.
func (s *shard) append(frame []byte) error {
	n := int64(len(frame))
	s.segSize += n
	s.walBytes += n
	// Copy out of the reusable scratch buffer so the next frame build cannot
	// mutate data already queued in s.buf.
	s.buf = append(s.buf, frame...)

	// Flush before a segment boundary so a frame never straddles two files.
	if s.segSize >= s.cfg.SegmentBytes || len(s.buf) >= writeBufferCap {
		if err := s.flushLocked(); err != nil {
			return err
		}
	}

	switch s.cfg.Sync {
	case SyncEveryOp:
		if err := s.flushLocked(); err != nil {
			return err
		}
		if err := s.f.Sync(); err != nil {
			return err
		}
	case SyncInterval:
		s.dirty = true
	}

	if s.segSize >= s.cfg.SegmentBytes {
		if err := s.rotateLocked(); err != nil {
			return err
		}
	}
	if s.walBytes >= s.cfg.CompactBytes {
		s.maybeCompactLocked()
	}
	return nil
}

const writeBufferCap = 64 << 10 // 64 KiB

// flushLocked writes all buffered frames to the current segment. Caller
// holds s.mu.
func (s *shard) flushLocked() error {
	if len(s.buf) == 0 {
		return nil
	}
	if _, err := s.f.Write(s.buf); err != nil {
		return err
	}
	s.buf = s.buf[:0]
	return nil
}

// rotateLocked flushes, closes the current segment and opens the next one.
// Caller holds s.mu.
func (s *shard) rotateLocked() error {
	if err := s.flushLocked(); err != nil {
		return err
	}
	if s.cfg.Sync != SyncNever {
		if err := s.f.Sync(); err != nil {
			return err
		}
	}
	if err := s.f.Close(); err != nil {
		return err
	}
	s.seqNext()
	f, err := openSegment(s.segmentPath(s.segSeq))
	if err != nil {
		return err
	}
	s.f = f
	s.segSize = 0
	if err := syncDir(s.dir); err != nil {
		return err
	}
	if s.walBytes >= s.cfg.CompactBytes {
		s.maybeCompactLocked()
	}
	return nil
}

func (s *shard) seqNext() {
	s.segSeq++
}

// maybeCompactLocked schedules a snapshot compaction when one is not already
// running. Compaction runs on its own goroutine but re-acquires s.mu, so the
// on-disk rewrite remains serialized with mutations; the goroutine only exists
// so a slow fsync does not block the trigger check itself.
func (s *shard) maybeCompactLocked() {
	if s.compacting {
		return
	}
	s.compacting = true
	s.compactWg.Add(1)
	go s.runCompaction()
}

// sync fsyncs the current segment when it holds unflushed data.
func (s *shard) sync() error {
	if s.cfg.Sync == SyncNever {
		return nil
	}
	s.mu.Lock()
	defer s.mu.Unlock()
	if s.f == nil {
		return nil
	}
	if err := s.flushLocked(); err != nil {
		return err
	}
	if err := s.f.Sync(); err != nil {
		return err
	}
	s.dirty = false
	return nil
}

// closeFile waits for any in-flight compaction, then fsyncs and closes the
// open segment.
func (s *shard) closeFile() error {
	s.compactWg.Wait()
	s.mu.Lock()
	defer s.mu.Unlock()
	if s.f == nil {
		return nil
	}
	var err error
	if ferr := s.flushLocked(); ferr != nil {
		err = ferr
	}
	if s.cfg.Sync != SyncNever {
		if serr := s.f.Sync(); serr != nil && err == nil {
			err = serr
		}
	}
	if cerr := s.f.Close(); cerr != nil && err == nil {
		err = cerr
	}
	s.f = nil
	return err
}
