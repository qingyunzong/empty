// Package segstore is a minimal version-segment data store that demonstrates
// safe integration with snapref's durable reclaim watermark.
//
// Data is written to one append-only segment file per global version. The
// segment files carry no metadata journal: their existence is idempotent and
// re-creating a segment with the same version is a no-op-compatible overwrite.
// Physical deletion only happens through ReclaimBelow, which the caller must
// invoke with a watermark already made durable by snapref.Manager.Reclaim.
// That ordering is what makes a SIGKILL mid-deletion harmless: after restart
// snapref can only reconstruct views whose versions are >= the watermark, and
// those segments were never eligible for deletion.
package segstore

import (
	"errors"
	"fmt"
	"os"
	"path/filepath"
	"sort"
	"strconv"
	"strings"
	"sync"
)

const segmentDirName = "segments"

// ErrNotFound means no segment exists for the requested version.
var ErrNotFound = errors.New("segstore: segment not found")

// Store is a directory of per-version segment files.
type Store struct {
	dir string
	mu  sync.Mutex
}

// Open creates the segment directory if needed and returns a Store.
func Open(root string) (*Store, error) {
	dir := filepath.Join(root, segmentDirName)
	if err := os.MkdirAll(dir, 0o755); err != nil {
		return nil, fmt.Errorf("segstore: mkdir: %w", err)
	}
	if err := fsyncDir(root); err != nil {
		return nil, err
	}
	return &Store{dir: dir}, nil
}

func segmentName(version uint64) string {
	return fmt.Sprintf("%020d.seg", version)
}

func parseSegmentName(name string) (uint64, bool) {
	if !strings.HasSuffix(name, ".seg") {
		return 0, false
	}
	stem := strings.TrimSuffix(name, ".seg")
	v, err := strconv.ParseUint(stem, 10, 64)
	if err != nil {
		return 0, false
	}
	return v, true
}

// Put atomically writes payload as the segment of version. Re-putting the
// same version overwrites deterministically.
func (s *Store) Put(version uint64, payload []byte) error {
	s.mu.Lock()
	defer s.mu.Unlock()

	final := filepath.Join(s.dir, segmentName(version))
	tmp := final + ".tmp"
	f, err := os.OpenFile(tmp, os.O_RDWR|os.O_CREATE|os.O_TRUNC, 0o644)
	if err != nil {
		return fmt.Errorf("segstore: create segment: %w", err)
	}
	if _, err := f.Write(payload); err != nil {
		f.Close()
		return fmt.Errorf("segstore: write segment: %w", err)
	}
	if err := f.Sync(); err != nil {
		f.Close()
		return fmt.Errorf("segstore: fsync segment: %w", err)
	}
	if err := f.Close(); err != nil {
		return err
	}
	if err := os.Rename(tmp, final); err != nil {
		return fmt.Errorf("segstore: rename segment: %w", err)
	}
	return fsyncDir(s.dir)
}

// Get reads the segment for version. Missing segments return ErrNotFound.
func (s *Store) Get(version uint64) ([]byte, error) {
	data, err := os.ReadFile(filepath.Join(s.dir, segmentName(version)))
	if os.IsNotExist(err) {
		return nil, fmt.Errorf("%w: version %d", ErrNotFound, version)
	}
	if err != nil {
		return nil, fmt.Errorf("segstore: read segment: %w", err)
	}
	return data, nil
}

// Has reports whether the segment for version exists.
func (s *Store) Has(version uint64) (bool, error) {
	_, err := os.Stat(filepath.Join(s.dir, segmentName(version)))
	if os.IsNotExist(err) {
		return false, nil
	}
	if err != nil {
		return false, err
	}
	return true, nil
}

// Versions returns all on-disk segment versions in ascending order.
func (s *Store) Versions() ([]uint64, error) {
	entries, err := os.ReadDir(s.dir)
	if err != nil {
		return nil, fmt.Errorf("segstore: list: %w", err)
	}
	out := make([]uint64, 0, len(entries))
	for _, e := range entries {
		if e.IsDir() {
			continue
		}
		if v, ok := parseSegmentName(e.Name()); ok {
			out = append(out, v)
		}
	}
	sort.Slice(out, func(i, j int) bool { return out[i] < out[j] })
	return out, nil
}

// ReclaimBelow deletes every segment with version strictly below watermark.
// A crash between individual unlinks is tolerated: the next call simply
// deletes whatever remains.
func (s *Store) ReclaimBelow(watermark uint64) error {
	s.mu.Lock()
	defer s.mu.Unlock()

	entries, err := os.ReadDir(s.dir)
	if err != nil {
		return fmt.Errorf("segstore: list for reclaim: %w", err)
	}
	for _, e := range entries {
		if e.IsDir() {
			continue
		}
		v, ok := parseSegmentName(e.Name())
		if !ok || v >= watermark {
			continue
		}
		if err := os.Remove(filepath.Join(s.dir, e.Name())); err != nil &&
			!os.IsNotExist(err) {
			return fmt.Errorf("segstore: remove segment %d: %w", v, err)
		}
	}
	return fsyncDir(s.dir)
}

func fsyncDir(dir string) error {
	d, err := os.Open(dir)
	if err != nil {
		return fmt.Errorf("segstore: open dir: %w", err)
	}
	defer d.Close()
	if err := d.Sync(); err != nil {
		return fmt.Errorf("segstore: fsync dir: %w", err)
	}
	return nil
}
