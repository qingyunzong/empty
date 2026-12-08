package doublebuf

import "time"

// maxCloseRetries bounds flush attempts during shutdown before the intact
// queue is spilled into the pending journal.
const maxCloseRetries = 8

// flusherLoop owns the single persistence path. Because there is exactly one
// flusher and batches enter the queue in seal order (which equals LSN order),
// frames land on disk in strictly ordered sequence.
func (s *Store) flusherLoop() {
	defer s.bgWG.Done()
	for {
		b := s.popNext()
		if b == nil {
			if s.closed.Load() {
				// Drain complete: nothing remains acknowledged but
				// unpersisted.
				s.flusherDone <- struct{}{}
				return
			}
			select {
			case <-s.stopCh:
				// stopCh fires only after the final seal; loop once more to
				// drain whatever was just enqueued.
				continue
			case <-s.flushEvent:
				continue
			}
		}
		if err := s.writeWithRetry(b); err != nil {
			// Shutdown overtook the retry loop. Preserve the intact batch
			// by re-enqueuing it; the spill path below persists the whole
			// remaining queue to the pending journal.
			s.queueMu.Lock()
			s.queue = append([]*batch{b}, s.queue...)
			s.queueMu.Unlock()
			if s.closed.Load() {
				s.spillOnShutdown()
				return
			}
			// Live errors keep retrying; the queue is never dropped, so no
			// acknowledged write is discarded.
			s.signalFlush()
			continue
		}
		s.afterFlush(b)
	}
}

// spillOnShutdown persists every queued batch to the pending journal. It is
// invoked only when normal flushing cannot finish during shutdown.
func (s *Store) spillOnShutdown() {
	s.queueMu.Lock()
	pending := append([]*batch(nil), s.queue...)
	s.queueMu.Unlock()
	if len(pending) == 0 {
		s.flusherDone <- struct{}{}
		return
	}
	if err := s.spill(pending); err != nil {
		s.flusherErr <- err
		return
	}
	s.queueMu.Lock()
	s.queue = nil
	s.queueMu.Unlock()
	for _, b := range pending {
		s.gate.release(b.bytes)
	}
	s.flusherDone <- struct{}{}
}

func (s *Store) popNext() *batch {
	s.queueMu.Lock()
	defer s.queueMu.Unlock()
	if len(s.queue) == 0 {
		return nil
	}
	b := s.queue[0]
	s.queue = s.queue[1:]
	return b
}

// writeWithRetry persists one batch, reopening the segment on rotation and
// backing off exponentially through transient disk failures. The batch stays
// alive in memory across every failed attempt.
func (s *Store) writeWithRetry(b *batch) error {
	frame, err := encodeFrame(b)
	if err != nil {
		return err
	}
	backoff := s.opt.RetryBase
	attempts := 0
	for {
		if err := s.ensureSegment(); err != nil {
			s.flushErrors.Add(1)
			attempts++
			if s.giveUpRetry(attempts) {
				return errStopped
			}
			s.sleepBackoff(backoff)
			backoff = s.bumpBackoff(backoff)
			continue
		}
		if err := s.segFile.Append(frame); err != nil {
			s.flushErrors.Add(1)
			// Never reuse a segment that saw an error: its on-disk length
			// is unknown after the failure. Rotate to a fresh file so the
			// retry writes a complete frame at a clean offset.
			s.abortSegment()
			attempts++
			if s.giveUpRetry(attempts) {
				return errStopped
			}
			s.sleepBackoff(backoff)
			backoff = s.bumpBackoff(backoff)
			continue
		}
		if err := s.segFile.Sync(); err != nil {
			s.flushErrors.Add(1)
			s.abortSegment()
			attempts++
			if s.giveUpRetry(attempts) {
				return errStopped
			}
			s.sleepBackoff(backoff)
			backoff = s.bumpBackoff(backoff)
			continue
		}
		s.segMu.Lock()
		s.segBytes += int64(len(frame))
		rotate := s.segBytes >= s.opt.SegmentBytes
		s.segMu.Unlock()
		if rotate {
			s.rotateSegment()
		}
		return nil
	}
}

// giveUpRetry bounds shutdown stalls: while running, retries are unbounded;
// after Close, only a bounded number of additional attempts are made before
// the intact queue is spilled to the pending journal.
func (s *Store) giveUpRetry(attempts int) bool {
	if !s.closed.Load() {
		return false
	}
	return attempts >= maxCloseRetries
}

func (s *Store) sleepBackoff(d time.Duration) {
	time.Sleep(d)
}

func (s *Store) bumpBackoff(cur time.Duration) time.Duration {
	next := cur * 2
	if next > s.opt.RetryMax || next <= 0 {
		return s.opt.RetryMax
	}
	return next
}

func (s *Store) ensureSegment() error {
	s.segMu.Lock()
	defer s.segMu.Unlock()
	if s.segFile != nil {
		return nil
	}
	f, err := s.fs.OpenAppend(s.segmentPath(s.segSeq))
	if err != nil {
		return err
	}
	s.segFile = f
	s.segBytes = 0
	return nil
}

func (s *Store) rotateSegment() {
	s.segMu.Lock()
	defer s.segMu.Unlock()
	if s.segFile != nil {
		_ = s.segFile.Close()
		s.segFile = nil
	}
	s.segSeq++
}

// abortSegment closes a segment that saw an IO error and advances the
// sequence number so retries write to a fresh file. Any partial bytes left
// in the old file form a CRC-checked torn tail and are skipped on recovery.
func (s *Store) abortSegment() {
	s.segMu.Lock()
	defer s.segMu.Unlock()
	if s.segFile != nil {
		_ = s.segFile.Close()
		s.segFile = nil
	}
	s.segSeq++
	s.segBytes = 0
}

func (s *Store) segmentPath(seq uint64) string {
	return join(s.dir, segmentsDir, segmentName(seq))
}

func segmentName(seq uint64) string {
	const digits = 10
	name := []byte("wal-")
	hex := []byte("0123456789")
	buf := make([]byte, digits)
	for i := digits - 1; i >= 0; i-- {
		buf[i] = hex[seq%10]
		seq /= 10
	}
	return string(append(name, buf...))
}

// afterFlush publishes the batch into the durable index, refunds its memory
// charge and advances counters.
func (s *Store) afterFlush(b *batch) {
	s.indexMu.Lock()
	for _, r := range b.recs {
		s.index[r.Key] = recordEntry{lsn: r.LSN, val: append([]byte(nil), r.Val...)}
	}
	s.indexMu.Unlock()

	s.flushBatch.Add(1)
	s.flushRecs.Add(uint64(len(b.recs)))
	s.gate.release(b.bytes)
}

// spill persists intact queued batches to the pending journal used by
// forced-shutdown recovery. Frames are identical to segment frames so replay
// needs only one code path.
func (s *Store) spill(pending []*batch) error {
	path := join(s.dir, pendingDir, pendingFile)
	f, err := s.fs.OpenAppend(path)
	if err != nil {
		return err
	}
	defer f.Close()
	for _, b := range pending {
		frame, err := encodeFrame(b)
		if err != nil {
			return err
		}
		if err := f.Append(frame); err != nil {
			return err
		}
	}
	return f.Sync()
}
