package segstore

import (
	"os"
	"time"
)

type sweepCandidate struct {
	name string
	path string
	size int64
}

// PendingDeletes returns the number of segments queued for erasure that
// have not been unlinked yet.
func (m *Manager) PendingDeletes() int {
	m.mu.Lock()
	defer m.mu.Unlock()
	n := 0
	for _, s := range m.segments {
		if s.pendingDelete {
			n++
		}
	}
	return n
}

// SweepNow physically erases queued files that no view or open handle
// pins. Files whose unlink fails stay queued for a later sweep.
func (m *Manager) SweepNow() (int, error) {
	m.mu.Lock()
	if m.closed {
		m.mu.Unlock()
		return 0, ErrStoreClosed
	}
	var pending []sweepCandidate
	for name, s := range m.segments {
		if s.pendingDelete && s.pins == 0 {
			pending = append(pending, sweepCandidate{name: name, path: s.path, size: s.entry.Size})
		}
	}
	m.mu.Unlock()

	var swept int
	var firstErr error
	var removed []sweepCandidate
	for _, c := range pending {
		if hook := m.opts.Hooks.SweepBeforeUnlink; hook != nil {
			if err := hook(c.name); err != nil {
				if err == ErrSimulatedCrash {
					return swept, err
				}
				if firstErr == nil {
					firstErr = err
				}
				continue
			}
		}
		if err := os.Remove(c.path); err != nil && !os.IsNotExist(err) {
			if firstErr == nil {
				firstErr = err
			}
			continue
		}
		removed = append(removed, c)
		swept++
	}
	if swept > 0 {
		if err := fsyncDir(m.dataDir); err != nil && firstErr == nil {
			firstErr = err
		}
	}

	if len(removed) > 0 {
		m.mu.Lock()
		for _, c := range removed {
			if s, ok := m.segments[c.name]; ok && s.pendingDelete && s.pins == 0 {
				delete(m.segments, c.name)
				m.stats.FilesSwept++
				m.stats.BytesSwept += c.size
			}
		}
		m.mu.Unlock()
	}
	return swept, firstErr
}

func (m *Manager) sweepLoop(interval time.Duration) {
	defer m.wg.Done()
	ticker := time.NewTicker(interval)
	defer ticker.Stop()
	for {
		select {
		case <-m.stopCh:
			return
		case <-ticker.C:
			_, _ = m.SweepNow()
		}
	}
}

// Close stops the background sweeper, performs a best-effort final sweep,
// closes the hot log and marks the store closed.
func (m *Manager) Close() error {
	m.mu.Lock()
	if m.closed {
		m.mu.Unlock()
		return nil
	}
	m.closed = true
	close(m.stopCh)
	hot := m.hot
	m.mu.Unlock()

	m.wg.Wait()
	_, _ = m.SweepNowClosed()
	if hot != nil {
		return hot.close()
	}
	return nil
}

// SweepNowClosed performs a sweep without rejecting a closed store; it is
// used during shutdown so queued, unpinned files do not wait for a reopen.
func (m *Manager) SweepNowClosed() (int, error) {
	m.mu.Lock()
	var pending []sweepCandidate
	for name, s := range m.segments {
		if s.pendingDelete && s.pins == 0 {
			pending = append(pending, sweepCandidate{name: name, path: s.path, size: s.entry.Size})
		}
	}
	m.mu.Unlock()

	var swept int
	var firstErr error
	var removed []sweepCandidate
	for _, c := range pending {
		if err := os.Remove(c.path); err != nil && !os.IsNotExist(err) {
			if firstErr == nil {
				firstErr = err
			}
			continue
		}
		removed = append(removed, c)
		swept++
	}
	if swept > 0 {
		if err := fsyncDir(m.dataDir); err != nil && firstErr == nil {
			firstErr = err
		}
	}
	m.mu.Lock()
	for _, c := range removed {
		if s, ok := m.segments[c.name]; ok && s.pendingDelete && s.pins == 0 {
			delete(m.segments, c.name)
			m.stats.FilesSwept++
			m.stats.BytesSwept += c.size
		}
	}
	m.mu.Unlock()
	return swept, firstErr
}
