package backupguard

import "sync"

// TruncateReport describes one safe truncation batch.
type TruncateReport struct {
	Through     uint64
	Deleted     []uint64
	CursorCount int
}

// Truncator coordinates background cleanup with retention cursors.
type Truncator struct {
	registry *Registry
	store    SegmentDeleter
	active   sync.Mutex
}

// NewTruncator creates a safe truncation coordinator.
func NewTruncator(registry *Registry, store SegmentDeleter) *Truncator {
	return &Truncator{registry: registry, store: store}
}

// SafeThrough returns the current global retention fence.
func (t *Truncator) SafeThrough() uint64 {
	return t.registry.SafeThrough()
}

// TryTruncate runs at most one deletion batch at a time. If another batch is
// active it returns skipped=true and no error. This keeps the cleanup loop
// non-blocking and prevents overlapping deletion batches.
func (t *Truncator) TryTruncate() (report TruncateReport, ran bool, err error) {
	if !t.active.TryLock() {
		return TruncateReport{}, false, nil
	}
	defer t.active.Unlock()
	report, err = t.Truncate()
	return report, true, err
}

// Truncate snapshots the minimum confirmed cursor position and deletes every
// retained segment at or below that fence. The registry read lock is held for
// the complete batch so a concurrent registration cannot introduce a lower
// retention floor after the fence is chosen.
func (t *Truncator) Truncate() (TruncateReport, error) {
	t.registry.mu.RLock()
	defer t.registry.mu.RUnlock()

	through := safeThroughLocked(t.registry.cursors)
	cursorCount := len(t.registry.cursors)
	deleted := t.store.DeleteUpTo(through)

	return TruncateReport{
		Through:     through,
		Deleted:     deleted,
		CursorCount: cursorCount,
	}, nil
}
