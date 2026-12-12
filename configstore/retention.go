package configstore

import (
	"fmt"
	"io"
	"os"
	"path/filepath"
	"sort"
	"time"
)

// ReclaimReport describes one retention and compaction pass.
type ReclaimReport struct {
	Retained       []uint64
	Removed        []uint64
	BeforeWALBytes int64
	AfterWALBytes  int64
	Compacted      bool
}

// Reclaim evaluates the active retention policy, drops expired in-memory
// version indexes, and atomically compacts the WAL when required.
//
// Versions still referenced by a caller-held Snapshot remain usable because
// snapshots are immutable Go values. Disk compaction only replaces the WAL
// with a checkpoint at the oldest retained version plus later batch frames.
func (s *Store) Reclaim() (ReclaimReport, error) {
	s.commitMu.Lock()
	defer s.commitMu.Unlock()

	if s.closed.Load() {
		return ReclaimReport{}, ErrClosed
	}
	return s.reclaimLocked(time.Now(), true)
}

func (s *Store) reclaimLocked(now time.Time, force bool) (ReclaimReport, error) {
	policy := s.Policy()
	oldIndex := s.index.Load().versions
	retainedSet := s.retainedVersionsLocked(now, policy)

	newVersions := make(map[uint64]*Snapshot, len(retainedSet))
	retained := make([]uint64, 0, len(retainedSet))
	removed := make([]uint64, 0)
	for version, snapshot := range oldIndex {
		if _, keep := retainedSet[version]; keep {
			newVersions[version] = snapshot
			retained = append(retained, version)
		} else {
			removed = append(removed, version)
		}
	}
	sort.Slice(retained, func(i, j int) bool { return retained[i] < retained[j] })
	sort.Slice(removed, func(i, j int) bool { return removed[i] < removed[j] })
	s.index.Store(&versionIndex{versions: newVersions})

	report := ReclaimReport{
		Retained:       retained,
		Removed:        removed,
		BeforeWALBytes: s.walBytes,
		AfterWALBytes:  s.walBytes,
	}

	shouldCompact := force || s.walBytes >= policy.WALCompactionBytes
	if !shouldCompact || len(retained) == 0 {
		return report, nil
	}

	baseVersion := retained[0]
	baseSnapshot := newVersions[baseVersion]
	afterBytes, err := s.compactLocked(baseSnapshot)
	if err != nil {
		return report, err
	}
	report.Compacted = true
	report.AfterWALBytes = afterBytes
	s.walBytes = afterBytes
	return report, nil
}

func (s *Store) retainedVersionsLocked(now time.Time, policy RetentionPolicy) map[uint64]struct{} {
	versions := s.index.Load().versions
	retained := make(map[uint64]struct{}, len(versions))
	retained[s.Current().Version()] = struct{}{}

	if policy.KeepLast == 0 && policy.MaxAge == 0 {
		for version := range versions {
			retained[version] = struct{}{}
		}
		return retained
	}

	if policy.KeepLast > 0 {
		allVersions := make([]uint64, 0, len(versions))
		for version := range versions {
			allVersions = append(allVersions, version)
		}
		sort.Slice(allVersions, func(i, j int) bool { return allVersions[i] > allVersions[j] })
		keep := int(policy.KeepLast)
		if keep > len(allVersions) {
			keep = len(allVersions)
		}
		for i := 0; i < keep; i++ {
			retained[allVersions[i]] = struct{}{}
		}
	}

	if policy.MaxAge > 0 {
		cutoff := now.Add(-policy.MaxAge)
		for version, snapshot := range versions {
			if !snapshot.CreatedAt().Before(cutoff) {
				retained[version] = struct{}{}
			}
		}
	}

	s.pinnedMu.RLock()
	for version := range s.pinned {
		if _, exists := versions[version]; exists {
			retained[version] = struct{}{}
		}
	}
	s.pinnedMu.RUnlock()

	return retained
}

// compactLocked atomically replaces wal.log with a checkpoint of base and the
// original complete batch frames after base. The caller holds commitMu.
func (s *Store) compactLocked(base *Snapshot) (int64, error) {
	records, _, err := scanWAL(s.wal)
	if err != nil {
		return 0, fmt.Errorf("scan WAL for compaction: %w", err)
	}

	tempPath := filepath.Join(s.dir, compactTempName)
	temp, err := os.OpenFile(tempPath, os.O_RDWR|os.O_CREATE|os.O_TRUNC, 0o600)
	if err != nil {
		return 0, fmt.Errorf("create compaction temp: %w", err)
	}

	checkpointFrame := encodeFrame(encodeSnapshotPayload(base.Version(), base.CreatedAt(), base.Root()))
	if err := writeAll(temp, checkpointFrame); err != nil {
		_ = temp.Close()
		_ = os.Remove(tempPath)
		return 0, fmt.Errorf("write checkpoint: %w", err)
	}

	var compactBytes int64 = int64(len(checkpointFrame))
	currentVersion := s.Current().Version()
	for _, record := range records {
		if record.Kind != kindBatch || record.Version <= base.Version() || record.Version > currentVersion {
			continue
		}
		if len(record.Frame) == 0 {
			_ = temp.Close()
			_ = os.Remove(tempPath)
			return 0, fmt.Errorf("missing raw frame for version %d", record.Version)
		}
		if err := writeAll(temp, record.Frame); err != nil {
			_ = temp.Close()
			_ = os.Remove(tempPath)
			return 0, fmt.Errorf("copy WAL frame version %d: %w", record.Version, err)
		}
		compactBytes += int64(len(record.Frame))
	}

	if err := temp.Sync(); err != nil {
		_ = temp.Close()
		_ = os.Remove(tempPath)
		return 0, fmt.Errorf("sync compaction temp: %w", err)
	}
	if err := temp.Close(); err != nil {
		_ = os.Remove(tempPath)
		return 0, fmt.Errorf("close compaction temp: %w", err)
	}

	if err := os.Rename(tempPath, s.walPath); err != nil {
		_ = os.Remove(tempPath)
		return 0, fmt.Errorf("replace WAL after compaction: %w", err)
	}
	if err := syncDirectory(s.dir); err != nil {
		s.broken.Store(true)
		return 0, fmt.Errorf("sync compacted WAL directory: %w", err)
	}

	newWAL, err := openWAL(s.walPath)
	if err != nil {
		s.broken.Store(true)
		return 0, fmt.Errorf("open compacted WAL: %w", err)
	}
	oldWAL := s.wal
	s.wal = newWAL
	if err := oldWAL.Close(); err != nil {
		s.broken.Store(true)
		return 0, fmt.Errorf("close old WAL after compaction: %w", err)
	}
	if info, statErr := newWAL.Stat(); statErr == nil {
		compactBytes = info.Size()
	}
	return compactBytes, nil
}

func writeAll(writer io.Writer, payload []byte) error {
	pending := payload
	for len(pending) > 0 {
		written, err := writer.Write(pending)
		if err != nil {
			return err
		}
		if written <= 0 {
			return io.ErrShortWrite
		}
		pending = pending[written:]
	}
	return nil
}
