package cfgsnap

import (
	"context"
	"sync/atomic"
	"time"
)

const defaultGroupInterval = 200 * time.Microsecond

// maxGroupSize caps how many revisions one flush absorbs so latency stays
// bounded even under a sustained request storm.
const maxGroupSize = 4096

// commitRequest is one batch handed from a caller to the group commit thread.
type commitRequest struct {
	entries []Entry
	rev     uint64
	err     error
	done    chan struct{}
}

// startGroupCommit launches the single background thread that owns all WAL
// writes. Serializing appends in one goroutine keeps the log order identical
// to revision order without holding the commit mutex across the fsync wait.
func (s *Store) startGroupCommit(interval time.Duration) {
	if interval <= 0 {
		interval = defaultGroupInterval
	}
	s.groupCh = make(chan *commitRequest, 1024)
	s.groupDone = make(chan struct{})
	s.groupStop = make(chan struct{})
	s.groupTimer = time.NewTicker(interval)
	go s.groupCommitLoop()
}

func (s *Store) groupCommitLoop() {
	defer close(s.groupDone)

	var pending []*commitRequest
	flush := func() {
		if len(pending) == 0 {
			return
		}
		batch := pending
		pending = nil

		s.commitMu.Lock()
		firstRev := atomic.LoadUint64(&s.headRev) + 1
		planned := make([]struct {
			req     *commitRequest
			entries []Entry
			rev     uint64
		}, 0, len(batch))

		var appendErr error
		rev := firstRev
		for _, req := range batch {
			req.rev = rev
			if appendErr == nil {
				if err := s.logOnly(req.entries, rev); err != nil {
					appendErr = err
				}
			}
			if appendErr != nil {
				// Earlier requests in this group may already be planned; their
				// outcome is finalized below once the flush result is known.
				req.err = appendErr
				continue
			}
			planned = append(planned, struct {
				req     *commitRequest
				entries []Entry
				rev     uint64
			}{req, req.entries, rev})
			rev++
		}

		// No revision is published to memory until the whole group is on disk.
		if len(planned) > 0 {
			if err := s.wal.commitPoint(); err != nil {
				appendErr = err
			}
		}
		if appendErr == nil {
			for _, p := range planned {
				s.replayBatch(p.entries, p.rev)
				close(p.req.done)
			}
		}
		if appendErr != nil {
			// Disk state is unreliable from here; refuse further commits rather
			// than risk diverging memory from the WAL.
			s.fatal.Store(true)
			for _, req := range batch {
				if req.err == nil {
					req.err = appendErr
				}
			}
			for _, p := range planned {
				if p.req.err == nil {
					p.req.err = appendErr
				}
			}
			for _, req := range batch {
				close(req.done)
			}
		}
		s.commitMu.Unlock()
	}

	for {
		if len(pending) >= maxGroupSize {
			flush()
		}
		select {
		case <-s.groupStop:
			flush()
			return
		case req := <-s.groupCh:
			pending = append(pending, req)
		case <-s.groupTimer.C:
			flush()
		}
	}
}

// logOnly appends one complete batch (entries + commit frame) without making
// it visible. Caller must hold commitMu. The commit frame landing in the same
// flush as its entries is what keeps each batch all-or-nothing on crash.
func (s *Store) logOnly(entries []Entry, newRev uint64) error {
	for i := range entries {
		payload, err := encodeEntry(newRev, entries[i])
		if err != nil {
			return err
		}
		if err := s.wal.append(recEntry, payload); err != nil {
			return err
		}
	}
	if err := s.wal.append(recCommit, encodeCommit(newRev, uint32(len(entries)))); err != nil {
		return err
	}
	return nil
}

// commitGroup enqueues a batch to the background thread and waits for it to
// be durably committed (or fail). Cancellation before dequeue is honored;
// once dequeued the batch completes to keep log and memory consistent.
func (s *Store) commitGroup(ctx context.Context, entries []Entry) (uint64, error) {
	req := &commitRequest{entries: entries, done: make(chan struct{})}
	select {
	case s.groupCh <- req:
	case <-ctx.Done():
		return 0, ctx.Err()
	case <-s.groupStop:
		return 0, ErrClosed
	}
	select {
	case <-req.done:
		return req.rev, req.err
	case <-ctx.Done():
		// The batch may still commit; wait for its result so the caller's
		// revision accounting stays accurate even on cancellation.
		<-req.done
		return req.rev, req.err
	}
}
