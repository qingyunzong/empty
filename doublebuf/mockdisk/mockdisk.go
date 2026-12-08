// Package mockdisk provides a fault-injecting doublebuf.FS used by tests.
//
// It models three classes of storage trouble:
//
//   - slow-disk jitter: every Append/Sync blocks for a configurable latency;
//   - transient errors: the first N configured write/sync operations fail;
//   - sudden power loss: PowerCut discards every un-synced byte and
//     invalidates open handles, matching real crash semantics where only the
//     synced prefix of each file survives.
package mockdisk

import (
	"bytes"
	"sort"
	"sync"
	"sync/atomic"
	"time"

	"prescreen.local/ps-03f1208f1f/doublebuf"
)

// MockDisk is an in-memory filesystem with fault injection.
type MockDisk struct {
	mu sync.Mutex

	files map[string]*memFile
	dirs  map[string]bool

	// AppendDelay and SyncDelay are injected before every matching call.
	// They are atomic so tests can tune latencies while the flusher runs.
	appendDelay atomic.Int64
	syncDelay   atomic.Int64

	// FailAppends / FailSyncs count down; while positive the matching
	// operation returns an error instead of completing.
	failAppends atomic.Int64
	failSyncs   atomic.Int64

	appends    atomic.Int64
	syncs      atomic.Int64
	appendErrs atomic.Int64
	syncErrs   atomic.Int64

	powered atomic.Bool
}

// New returns an empty, powered-on mock disk.
func New() *MockDisk {
	m := &MockDisk{
		files: make(map[string]*memFile),
		dirs:  make(map[string]bool),
	}
	m.powered.Store(true)
	return m
}

// SetSlowDisk installs fixed append/sync latencies to model a jittering disk.
func (m *MockDisk) SetSlowDisk(appendDelay, syncDelay time.Duration) {
	m.appendDelay.Store(int64(appendDelay))
	m.syncDelay.Store(int64(syncDelay))
}

// FailNextAppends makes the next n Append calls fail.
func (m *MockDisk) FailNextAppends(n int64) { m.failAppends.Add(n) }

// FailNextSyncs makes the next n Sync calls fail.
func (m *MockDisk) FailNextSyncs(n int64) { m.failSyncs.Add(n) }

// PowerCut simulates abrupt power loss: open handles go stale and all bytes
// written after the last Sync vanish from every file.
func (m *MockDisk) PowerCut() {
	m.mu.Lock()
	defer m.mu.Unlock()
	m.powered.Store(false)
	for _, f := range m.files {
		f.mu.Lock()
		f.stale = true
		f.buf = append([]byte(nil), f.synced...)
		f.mu.Unlock()
	}
}

// PowerOn restores service after an outage; synced data stays intact.
func (m *MockDisk) PowerOn() { m.powered.Store(true) }

// IsPowered reports the current power state.
func (m *MockDisk) IsPowered() bool { return m.powered.Load() }

// Counters returns aggregate operation counts for test assertions.
type Counters struct {
	Appends    int64
	Syncs      int64
	AppendErrs int64
	SyncErrs   int64
}

func (m *MockDisk) Counters() Counters {
	return Counters{
		Appends:    m.appends.Load(),
		Syncs:      m.syncs.Load(),
		AppendErrs: m.appendErrs.Load(),
		SyncErrs:   m.syncErrs.Load(),
	}
}

// MkdirAll implements doublebuf.FS.
func (m *MockDisk) MkdirAll(path string) error {
	m.mu.Lock()
	defer m.mu.Unlock()
	if !m.powered.Load() {
		return ErrStale
	}
	m.dirs[path] = true
	return nil
}

// List implements doublebuf.FS.
func (m *MockDisk) List(path string) ([]string, error) {
	m.mu.Lock()
	defer m.mu.Unlock()
	prefix := path + "/"
	seen := make(map[string]bool)
	for name := range m.files {
		if len(name) > len(prefix) && name[:len(prefix)] == prefix {
			rest := name[len(prefix):]
			if idx := bytes.IndexByte([]byte(rest), '/'); idx >= 0 {
				continue
			}
			seen[rest] = true
		}
	}
	out := make([]string, 0, len(seen))
	for name := range seen {
		out = append(out, name)
	}
	sort.Strings(out)
	return out, nil
}

// ReadAll implements doublebuf.FS.
func (m *MockDisk) ReadAll(path string) ([]byte, error) {
	m.mu.Lock()
	f, ok := m.files[path]
	m.mu.Unlock()
	if !ok {
		return nil, ErrNotExist
	}
	f.mu.Lock()
	defer f.mu.Unlock()
	return append([]byte(nil), f.synced...), nil
}

// OpenAppend implements doublebuf.FS.
func (m *MockDisk) OpenAppend(path string) (doublebuf.WALFile, error) {
	m.mu.Lock()
	defer m.mu.Unlock()
	if !m.powered.Load() {
		return nil, ErrStale
	}
	f, ok := m.files[path]
	if !ok {
		f = &memFile{name: path}
		m.files[path] = f
	}
	f.mu.Lock()
	f.stale = false
	// A normal reopen continues from every written byte. Only PowerCut is
	// allowed to roll buf back to the synced prefix, so handle rotation and
	// transient-error reopen preserve buffered data exactly like a real
	// open(O_APPEND) on a file whose page cache survived.
	f.buf = append([]byte(nil), f.buf...)
	f.mu.Unlock()
	return &handle{f: f, disk: m}, nil
}

// Remove implements doublebuf.FS.
func (m *MockDisk) Remove(path string) error {
	m.mu.Lock()
	defer m.mu.Unlock()
	if !m.powered.Load() {
		return ErrStale
	}
	if _, ok := m.files[path]; !ok {
		return ErrNotExist
	}
	delete(m.files, path)
	return nil
}

type memFile struct {
	mu     sync.Mutex
	name   string
	buf    []byte
	synced []byte
	stale  bool
}

type handle struct {
	f    *memFile
	disk *MockDisk
}

func (h *handle) Append(p []byte) error {
	if d := h.disk.appendDelay.Load(); d > 0 {
		time.Sleep(time.Duration(d))
	}
	h.disk.appends.Add(1)
	if h.disk.failAppends.Add(-1) >= 0 {
		h.disk.appendErrs.Add(1)
		return ErrTransient
	}
	h.f.mu.Lock()
	defer h.f.mu.Unlock()
	if h.f.stale || !h.disk.powered.Load() {
		return ErrStale
	}
	h.f.buf = append(h.f.buf, p...)
	return nil
}

func (h *handle) Sync() error {
	if d := h.disk.syncDelay.Load(); d > 0 {
		time.Sleep(time.Duration(d))
	}
	h.disk.syncs.Add(1)
	if h.disk.failSyncs.Add(-1) >= 0 {
		h.disk.syncErrs.Add(1)
		return ErrTransient
	}
	h.f.mu.Lock()
	defer h.f.mu.Unlock()
	if h.f.stale || !h.disk.powered.Load() {
		return ErrStale
	}
	h.f.synced = append([]byte(nil), h.f.buf...)
	return nil
}

func (h *handle) Close() error {
	h.f.mu.Lock()
	defer h.f.mu.Unlock()
	if h.f.stale {
		return ErrStale
	}
	return nil
}

// SyncedSize returns the durable byte length of a file, for tests.
func (m *MockDisk) SyncedSize(path string) int {
	m.mu.Lock()
	f, ok := m.files[path]
	m.mu.Unlock()
	if !ok {
		return -1
	}
	f.mu.Lock()
	defer f.mu.Unlock()
	return len(f.synced)
}

// SnapshotPaths returns all stored file paths, for test inspection.
func (m *MockDisk) SnapshotPaths() []string {
	m.mu.Lock()
	defer m.mu.Unlock()
	out := make([]string, 0, len(m.files))
	for name := range m.files {
		out = append(out, name)
	}
	sort.Strings(out)
	return out
}
