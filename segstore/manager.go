package segstore

import (
	"errors"
	"fmt"
	"hash/crc32"
	"io"
	"os"
	"path/filepath"
	"sort"
	"strings"
	"sync"
	"time"
)

// Errors returned by the store.
var (
	// ErrSimulatedCrash is returned by configured fault hooks to model a
	// process crash. The store deliberately leaves on-disk state exactly
	// as it was at the hook point; callers are expected to reopen.
	ErrSimulatedCrash = errors.New("segstore: simulated crash")

	ErrInvalidID         = errors.New("segstore: invalid segment id")
	ErrAlreadyExists     = errors.New("segstore: segment already exists")
	ErrNotFound          = errors.New("segstore: segment not found")
	ErrStoreClosed       = errors.New("segstore: store closed")
	ErrReferencedMissing = errors.New("segstore: manifest references a missing data file")
	ErrResidualFile      = errors.New("segstore: unreconciled file left in data directory")
)

// FaultHooks injects failures at precise durability boundaries. Every hook
// is optional; returning ErrSimulatedCrash models a hard crash (no
// cleanup, no rollback), any other error models a failed I/O operation
// (temp files are cleaned up where applicable).
type FaultHooks struct {
	// HotLogCreate fires after a seg-create record is written, before fsync.
	HotLogCreate func() error
	// DataTempFsync fires after segment bytes hit the temp file, before
	// the temp file fsync completes.
	DataTempFsync func() error
	// DataRename fires after the temp file fsync, before the atomic
	// rename to the final data file name.
	DataRename func() error
	// HotLogEvict fires after a seg-evict record is written, before fsync.
	HotLogEvict func() error
	// ManifestTempFsync fires when a versioned manifest temp file is
	// durable, before its atomic rename.
	ManifestTempFsync func(version uint64) error
	// CurrentTempFsync fires when the CURRENT pointer temp file is
	// durable, before its atomic rename.
	CurrentTempFsync func(version uint64) error
	// SweepBeforeUnlink fires immediately before a queued file is removed.
	SweepBeforeUnlink func(id string) error
}

func (h FaultHooks) manifestHook(version uint64) func() error {
	if h.ManifestTempFsync == nil {
		return nil
	}
	return func() error { return h.ManifestTempFsync(version) }
}

func (h FaultHooks) currentHook(version uint64) func() error {
	if h.CurrentTempFsync == nil {
		return nil
	}
	return func() error { return h.CurrentTempFsync(version) }
}

// Options configures a Manager.
type Options struct {
	// RetainManifestVersions is the number of versioned manifest files
	// retained on disk (including CURRENT). Defaults to 8.
	RetainManifestVersions int
	// SweepInterval is the background erasure interval. Zero disables the
	// background sweeper; call SweepNow manually. Defaults to one second.
	SweepInterval time.Duration
	// Hooks installs fault-injection points.
	Hooks FaultHooks
}

// Stats reports lifetime counters of a Manager.
type Stats struct {
	Creates            int64
	EvictionsQueued    int64
	FilesSwept         int64
	BytesSwept         int64
	OrphansReclaimed   int64
	TempFilesReclaimed int64
	HotLogAdopted      int64
	MissingReferenced  int64
}

type segmentState struct {
	entry         SegmentEntry
	path          string
	live          bool
	pendingDelete bool
	pins          int
}

// Manager is the crash-safe segment store. It is safe for concurrent use.
type Manager struct {
	root        string
	dataDir     string
	manifestDir string
	opts        Options

	mu       sync.Mutex
	segments map[string]*segmentState // keyed by data file name
	manifest *Manifest
	hot      *HotLog
	closed   bool
	stats    Stats

	stopCh chan struct{}
	wg     sync.WaitGroup
}

// Open (re)opens a store at root and runs startup reconciliation:
// half-finished temp files and unreferenced data files are reclaimed,
// while every file referenced by the effective manifest or the hot log is
// retained.
func Open(root string, opts Options) (*Manager, error) {
	if opts.RetainManifestVersions <= 0 {
		opts.RetainManifestVersions = 8
	}
	dataDir := root
	manifestDir := filepath.Join(root, manifestDirName)
	if err := os.MkdirAll(manifestDir, 0o700); err != nil {
		return nil, err
	}

	m := &Manager{
		root:        root,
		dataDir:     dataDir,
		manifestDir: manifestDir,
		opts:        opts,
		segments:    make(map[string]*segmentState),
		stopCh:      make(chan struct{}),
	}

	if err := m.reconcile(); err != nil {
		return nil, err
	}

	hot, err := openHotLog(dataDir)
	if err != nil {
		return nil, err
	}
	m.hot = hot

	interval := opts.SweepInterval
	if interval == 0 {
		interval = time.Second
	}
	m.wg.Add(1)
	go m.sweepLoop(interval)
	return m, nil
}

func validateID(id string) error {
	if id == "" || id == "." || id == ".." {
		return ErrInvalidID
	}
	if filepath.Base(id) != id || strings.ContainsAny(id, `/\`) || strings.ContainsRune(id, 0) {
		return ErrInvalidID
	}
	return nil
}

func segmentDataName(id string) string {
	return dataPrefix + id + dataSuffix
}

// Stats returns a snapshot of the store counters.
func (m *Manager) Stats() Stats {
	m.mu.Lock()
	defer m.mu.Unlock()
	return m.stats
}

// CurrentVersion returns the in-memory manifest version.
func (m *Manager) CurrentVersion() uint64 {
	m.mu.Lock()
	defer m.mu.Unlock()
	return m.manifest.Version
}

// CreateSegment durably creates a segment from r. The hot-log record is
// forced first, bytes are written via a temp file and renamed, and only a
// successful manifest commit makes the segment visible. A returned error
// (including ErrSimulatedCrash) means durability was not confirmed;
// reopening reconciles any partial state.
func (m *Manager) CreateSegment(id string, r io.Reader) (*Manifest, error) {
	if err := validateID(id); err != nil {
		return nil, err
	}
	name := segmentDataName(id)

	m.mu.Lock()
	defer m.mu.Unlock()
	if m.closed {
		return nil, ErrStoreClosed
	}
	if _, exists := m.segments[name]; exists {
		return nil, ErrAlreadyExists
	}

	// Barrier 0 (WAL): the intent is durable before any data file exists.
	if err := m.hot.Append(HotEvent{Kind: HotEventCreate, Name: name}, m.opts.Hooks.HotLogCreate); err != nil {
		return nil, err
	}

	tmpPath := uniqueTemp(m.dataDir, name)
	finalPath := filepath.Join(m.dataDir, name)
	size, crc, err := writeSegmentFile(tmpPath, r, m.opts.Hooks.DataTempFsync)
	if err != nil {
		return nil, err
	}
	if m.opts.Hooks.DataRename != nil {
		if err := m.opts.Hooks.DataRename(); err != nil {
			if err != ErrSimulatedCrash {
				os.Remove(tmpPath)
			}
			return nil, err
		}
	}
	if err := os.Rename(tmpPath, finalPath); err != nil {
		os.Remove(tmpPath)
		return nil, err
	}
	if err := fsyncDir(m.dataDir); err != nil {
		return nil, err
	}

	entry := SegmentEntry{ID: id, Name: name, Size: size, CRC: crc}
	next := m.manifestWith(entry, true)
	if err := m.commitLocked(next); err != nil {
		return nil, err
	}
	m.segments[name] = &segmentState{entry: entry, path: finalPath, live: true}
	m.stats.Creates++
	return m.snapshotManifestLocked(), nil
}

// EvictSegment removes id from the live set behind the two deletion
// barriers. The seg-evict WAL record and a manifest without the entry are
// made durable first; the file is only queued for physical erasure and is
// unlinked later by the sweeper once no view pins it.
func (m *Manager) EvictSegment(id string) error {
	if err := validateID(id); err != nil {
		return err
	}
	name := segmentDataName(id)

	m.mu.Lock()
	defer m.mu.Unlock()
	if m.closed {
		return ErrStoreClosed
	}
	state, ok := m.segments[name]
	if !ok || !state.live {
		return ErrNotFound
	}

	// Manifest commit barrier, step 1: durable evict intent in the WAL.
	if err := m.hot.Append(HotEvent{Kind: HotEventEvict, Name: name}, m.opts.Hooks.HotLogEvict); err != nil {
		return err
	}
	// Manifest commit barrier, step 2: durable manifest without the entry.
	next := m.manifestWith(state.entry, false)
	if err := m.commitLocked(next); err != nil {
		return err
	}

	state.live = false
	state.pendingDelete = true
	m.stats.EvictionsQueued++
	return nil
}

func (m *Manager) manifestWith(entry SegmentEntry, add bool) *Manifest {
	next := &Manifest{Version: m.manifest.Version + 1}
	entries := make([]SegmentEntry, 0, len(m.manifest.Segments)+1)
	for _, e := range m.manifest.Segments {
		if e.Name == entry.Name {
			continue
		}
		entries = append(entries, e)
	}
	if add {
		entries = append(entries, entry)
	}
	sort.Slice(entries, func(i, j int) bool { return entries[i].Name < entries[j].Name })
	next.Segments = entries
	return next
}

func (m *Manager) commitLocked(next *Manifest) error {
	err := commitManifest(manifestCommitParams{
		dir:            m.manifestDir,
		manifest:       next,
		retainVersions: m.opts.RetainManifestVersions,
		hooks:          m.opts.Hooks,
	})
	if err != nil {
		return err
	}
	m.manifest = next
	return nil
}

func (m *Manager) snapshotManifestLocked() *Manifest {
	cp := &Manifest{Version: m.manifest.Version, CRC: m.manifest.CRC}
	cp.Segments = append(cp.Segments, m.manifest.Segments...)
	return cp
}

// writeSegmentFile streams r into path, fsyncs it and returns its size and
// CRC32.
func writeSegmentFile(path string, r io.Reader, hook func() error) (int64, uint32, error) {
	f, err := os.OpenFile(path, os.O_WRONLY|os.O_CREATE|os.O_EXCL, 0o600)
	if err != nil {
		return 0, 0, err
	}
	hash := crc32.NewIEEE()
	buf := make([]byte, 32*1024)
	var size int64
	for {
		n, readErr := r.Read(buf)
		if n > 0 {
			chunk := buf[:n]
			if _, err := f.Write(chunk); err != nil {
				f.Close()
				os.Remove(path)
				return 0, 0, err
			}
			if _, err := hash.Write(chunk); err != nil {
				panic(err) // crc32 never errors
			}
			size += int64(n)
		}
		if readErr == io.EOF {
			break
		}
		if readErr != nil {
			f.Close()
			os.Remove(path)
			return 0, 0, readErr
		}
	}
	if err := f.Sync(); err != nil {
		f.Close()
		os.Remove(path)
		return 0, 0, err
	}
	if hook != nil {
		if err := hook(); err != nil {
			f.Close()
			if err != ErrSimulatedCrash {
				os.Remove(path)
			}
			return 0, 0, err
		}
	}
	if err := f.Close(); err != nil {
		os.Remove(path)
		return 0, 0, err
	}
	return size, hash.Sum32(), nil
}

// Audit verifies the store's core safety invariants and returns an error
// describing the first violation found:
//   - every manifest-referenced data file exists with matching size/CRC;
//   - every owned data file on disk is either manifest-live or queued for
//     erasure (no unaccounted file, no temp residue);
//   - pin counters are non-negative.
func (m *Manager) Audit() error {
	m.mu.Lock()
	defer m.mu.Unlock()

	manifestFiles := make(map[string]SegmentEntry, len(m.manifest.Segments))
	for _, e := range m.manifest.Segments {
		manifestFiles[e.Name] = e
		size, crc, err := fileSizeCRC(filepath.Join(m.dataDir, e.Name))
		if err != nil {
			return fmt.Errorf("audit: referenced file %s unreadable: %w", e.Name, err)
		}
		if size != e.Size || crc != e.CRC {
			return fmt.Errorf("audit: file %s mismatch (want size=%d crc=%#x, got size=%d crc=%#x)",
				e.Name, e.Size, e.CRC, size, crc)
		}
		state, ok := m.segments[e.Name]
		if !ok || !state.live || state.pendingDelete {
			return fmt.Errorf("audit: manifest entry %s missing live in-memory state", e.Name)
		}
		if state.pins < 0 {
			return fmt.Errorf("audit: negative pin count for %s", e.Name)
		}
	}

	entries, err := os.ReadDir(m.dataDir)
	if err != nil {
		return err
	}
	for _, ent := range entries {
		if ent.IsDir() || ent.Name() == hotLogName {
			continue
		}
		name := ent.Name()
		if !strings.HasPrefix(name, dataPrefix) {
			continue
		}
		if isTempName(name) {
			return fmt.Errorf("%w: temp file %s", ErrResidualFile, name)
		}
		state, ok := m.segments[name]
		if !ok {
			return fmt.Errorf("%w: %s", ErrResidualFile, name)
		}
		if state.live {
			if _, inManifest := manifestFiles[name]; !inManifest {
				return fmt.Errorf("audit: live file %s absent from manifest", name)
			}
		}
		if state.pins < 0 {
			return fmt.Errorf("audit: negative pin count for %s", name)
		}
	}
	return nil
}
