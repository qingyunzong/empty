package segmentdir

import "time"

// enqueueReclaim signals that an obsolete segment may be ready for reclaim.
// The queue is only a wakeup channel; reclaimPending scans entry state, so a
// signal that races with an in-flight drain can never be lost. Called with
// d.mu held (commit path) or from snapshot release.
func (d *Directory) enqueueReclaim(id uint64) {
	d.reclaimMu.Lock()
	d.reclaimQ = append(d.reclaimQ, id)
	d.reclaimMu.Unlock()
	d.kickReclaim()
}

func (d *Directory) kickReclaim() {
	select {
	case d.reclaimWake <- struct{}{}:
	default:
	}
}

func (d *Directory) drainReclaimQueue() []uint64 {
	d.reclaimMu.Lock()
	q := d.reclaimQ
	d.reclaimQ = nil
	d.reclaimMu.Unlock()
	return q
}

// reclaimLoop is the single reclaimer. Serializing reclaims makes the
// per-segment reclaim CAS the only synchronization needed and guarantees a
// segment's storage is removed at most once.
func (d *Directory) reclaimLoop() {
	defer close(d.doneCh)
	ticker := time.NewTicker(time.Second)
	defer ticker.Stop()
	for {
		// Drain every item currently queued, then loop back to the select so a
		// kick that arrived mid-drain is not lost.
		d.reclaimPending()
		select {
		case <-d.stopCh:
			d.reclaimPending()
			return
		case <-d.reclaimWake:
		case <-ticker.C:
		}
	}
}

func (d *Directory) reclaimPending() {
	// Serialize all reclaim passes (background loop and any synchronous
	// caller). A caller that blocks here observes the full prior pass before
	// running its own, so synchronous reclamation is deterministic.
	d.reclaimRun.Lock()
	defer d.reclaimRun.Unlock()
	// Drop the wakeup list; the state scan below is the source of truth.
	d.drainReclaimQueue()
	d.mu.RLock()
	candidates := make([]*segEntry, 0, len(d.entries))
	for _, e := range d.entries {
		if e.state.Load() == uint32(stateObsolete) && e.refs.Load() == 0 {
			candidates = append(candidates, e)
		}
	}
	d.mu.RUnlock()

	var retry []uint64
	for _, e := range candidates {
		id := e.seg.ID
		// Safety argument: pinning only happens on active entries under
		// d.mu.RLock, and a segment reaches stateObsolete only while a writer
		// holds d.mu.Lock, so no new refs can be acquired once obsolete. The
		// CAS therefore only succeeds for an unreferenced, doomed segment.
		if e.refs.Load() != 0 ||
			!e.state.CompareAndSwap(uint32(stateObsolete), uint32(stateReaped)) {
			continue
		}
		var err error
		if !d.cfg.NoReclaim {
			err = d.cfg.Reclaim(e.seg.File)
		}
		if err != nil {
			// Revert to obsolete and retry later; the manifest already
			// durably excluded this segment from the active set. A snapshot
			// cannot appear here (obsolete entries can never be re-pinned),
			// but guard the transition defensively.
			if e.refs.Load() == 0 {
				e.state.Store(uint32(stateObsolete))
			}
			retry = append(retry, id)
			continue
		}
		d.mu.Lock()
		if e.refs.Load() == 0 {
			delete(d.entries, id)
		}
		d.mu.Unlock()
	}
	if len(retry) > 0 {
		d.reclaimMu.Lock()
		d.reclaimQ = append(d.reclaimQ, retry...)
		d.reclaimMu.Unlock()
	}
}

// waitForReclaim runs one reclaim pass after any in-flight pass, guaranteeing
// every obsolete, unreferenced segment visible now is reclaimed. Test helper;
// cheap enough for production use too.
func (d *Directory) waitForReclaim() {
	d.kickReclaim()
	d.reclaimPending()
}

// syncerLoop periodically fsyncs the manifest so background-durability mode
// bounds the amount of un-fsynced data without paying an fsync per operation.
func (d *Directory) syncerLoop() {
	interval := d.cfg.SyncInterval
	if interval <= 0 {
		interval = time.Second
	}
	t := time.NewTicker(interval)
	defer t.Stop()
	for {
		select {
		case <-d.stopCh:
			return
		case <-t.C:
			_ = d.j.sync()
		}
	}
}

// Close flushes the manifest, stops background workers and drains pending
// reclamation. It is idempotent.
func (d *Directory) Close() error {
	var err error
	d.stopOnce.Do(func() {
		d.mu.Lock()
		d.closed = true
		d.mu.Unlock()

		close(d.stopCh)
		<-d.doneCh
		err = d.j.sync()
		if cerr := d.j.close(); cerr != nil && err == nil {
			err = cerr
		}
	})
	return err
}
