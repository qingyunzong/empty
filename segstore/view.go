package segstore

import (
	"errors"
	"os"
)

// View is a pinned, immutable snapshot of the live segment set. While a
// view is open none of its files can be physically erased, even if
// EvictSegment has already removed them from newer manifests.
type View struct {
	m        *Manager
	manifest *Manifest
	closed   bool
}

// AcquireView pins the current manifest snapshot and increments the pin
// count of every segment in it.
func (m *Manager) AcquireView() (*View, error) {
	m.mu.Lock()
	defer m.mu.Unlock()
	if m.closed {
		return nil, ErrStoreClosed
	}
	for _, e := range m.manifest.Segments {
		if s, ok := m.segments[e.Name]; ok {
			s.pins++
		}
	}
	return &View{m: m, manifest: m.snapshotManifestLocked()}, nil
}

// Manifest returns the pinned manifest snapshot.
func (v *View) Manifest() *Manifest {
	return v.manifest
}

// Open opens one segment of the view for reading. The returned handle
// holds an additional pin until it is closed.
func (v *View) Open(id string) (*SegmentHandle, error) {
	if v.closed {
		return nil, errors.New("segstore: view closed")
	}
	name := segmentDataName(id)
	entry, ok := v.manifest.Lookup(name)
	if !ok {
		return nil, ErrNotFound
	}

	v.m.mu.Lock()
	defer v.m.mu.Unlock()
	if v.m.closed {
		return nil, ErrStoreClosed
	}
	state, ok := v.m.segments[name]
	if !ok {
		return nil, ErrNotFound
	}
	f, err := os.Open(state.path)
	if err != nil {
		return nil, err
	}
	state.pins++
	return &SegmentHandle{f: f, m: v.m, name: name, entry: entry}, nil
}

// Close releases all pins held by the view. It is idempotent.
func (v *View) Close() error {
	v.m.mu.Lock()
	defer v.m.mu.Unlock()
	if v.closed {
		return nil
	}
	v.closed = true
	for _, e := range v.manifest.Segments {
		if s, ok := v.m.segments[e.Name]; ok && s.pins > 0 {
			s.pins--
		}
	}
	return nil
}

// SegmentHandle is an open segment file. It keeps the underlying file
// pinned against erasure until Close.
type SegmentHandle struct {
	f     *os.File
	m     *Manager
	name  string
	entry SegmentEntry
}

// File exposes the underlying open file for reading.
func (h *SegmentHandle) File() *os.File { return h.f }

// Entry returns the manifest entry recorded when the handle was opened.
func (h *SegmentHandle) Entry() SegmentEntry { return h.entry }

// Close closes the file and releases the extra pin. It is idempotent.
func (h *SegmentHandle) Close() error {
	if h.f == nil {
		return nil
	}
	err := h.f.Close()
	h.f = nil
	h.m.mu.Lock()
	defer h.m.mu.Unlock()
	if s, ok := h.m.segments[h.name]; ok && s.pins > 0 {
		s.pins--
	}
	return err
}
