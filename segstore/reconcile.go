package segstore

import (
	"fmt"
	"hash/crc32"
	"io"
	"os"
	"path/filepath"
	"strings"
)

// reconcile performs startup recovery. It never deletes destructively on
// doubt: a data file survives unless it is provably absent from both the
// effective manifest and the hot-log live set.
func (m *Manager) reconcile() error {
	// 1. Temp files left in the manifest directory are always half-written
	//    atomic-write artifacts and can never be a committed manifest.
	n, err := removeTempFiles(m.manifestDir)
	if err != nil {
		return err
	}
	m.stats.TempFilesReclaimed += int64(n)

	// 2. Load the effective manifest (CURRENT target or best version).
	manifest, _, err := loadManifest(m.manifestDir)
	if err != nil {
		return err
	}

	// 3. Every manifest-referenced file must exist and match its checksum.
	//    A missing protected file is hard failure: the store refuses to
	//    silently lose data rather than reconciling it away.
	manifestFiles := make(map[string]SegmentEntry, len(manifest.Segments))
	for _, e := range manifest.Segments {
		manifestFiles[e.Name] = e
		path := filepath.Join(m.dataDir, e.Name)
		size, crc, err := fileSizeCRC(path)
		if os.IsNotExist(err) {
			m.stats.MissingReferenced++
			return fmt.Errorf("%w: %s", ErrReferencedMissing, e.Name)
		}
		if err != nil {
			return err
		}
		if size != e.Size || crc != e.CRC {
			return fmt.Errorf("segstore: protected segment corrupt: %s", e.Name)
		}
	}

	// 4. Replay the hot log and derive the WAL live set (creates minus
	//    evicts). A torn tail is ignored by the replay itself.
	events, err := replayHotLog(m.dataDir)
	if err != nil {
		return err
	}
	hotLive := make(map[string]HotEvent)
	for _, ev := range events {
		switch ev.Kind {
		case HotEventCreate:
			hotLive[ev.Name] = ev
		case HotEventEvict:
			delete(hotLive, ev.Name)
		}
	}

	// 5. Scan the data directory. Protected = manifest files plus hot-log
	//    live files that actually exist on disk.
	entries, err := os.ReadDir(m.dataDir)
	if err != nil {
		return err
	}
	protected := make(map[string]bool, len(manifestFiles)+len(hotLive))
	for name := range manifestFiles {
		protected[name] = true
	}
	for name := range hotLive {
		if _, err := os.Stat(filepath.Join(m.dataDir, name)); err == nil {
			protected[name] = true
		}
	}

	var orphans, temps []string
	for _, e := range entries {
		if e.IsDir() || e.Name() == hotLogName {
			continue
		}
		name := e.Name()
		if !strings.HasPrefix(name, dataPrefix) {
			continue // not a file this store owns
		}
		if protected[name] {
			continue
		}
		if isTempName(name) {
			temps = append(temps, name)
		} else {
			orphans = append(orphans, name)
		}
	}

	for _, name := range temps {
		if err := os.Remove(filepath.Join(m.dataDir, name)); err != nil && !os.IsNotExist(err) {
			return err
		}
		m.stats.TempFilesReclaimed++
	}
	for _, name := range orphans {
		if err := os.Remove(filepath.Join(m.dataDir, name)); err != nil && !os.IsNotExist(err) {
			return err
		}
		m.stats.OrphansReclaimed++
	}
	if len(temps)+len(orphans) > 0 {
		if err := fsyncDir(m.dataDir); err != nil {
			return err
		}
	}

	// 6. Adopt hot-log-only segments into a fresh manifest version so the
	//    post-recovery manifest is authoritative for everything on disk.
	adopted := 0
	nextEntries := make([]SegmentEntry, 0, len(protected))
	seen := make(map[string]bool, len(protected))
	for _, e := range manifest.Segments {
		nextEntries = append(nextEntries, e)
		seen[e.Name] = true
	}
	for name := range hotLive {
		if seen[name] {
			continue
		}
		path := filepath.Join(m.dataDir, name)
		size, crc, err := fileSizeCRC(path)
		if os.IsNotExist(err) {
			continue // dangling create record: nothing to adopt
		}
		if err != nil {
			return err
		}
		nextEntries = append(nextEntries, SegmentEntry{
			ID:   idFromDataName(name),
			Name: name,
			Size: size,
			CRC:  crc,
		})
		seen[name] = true
		adopted++
	}

	if adopted > 0 {
		next := &Manifest{Version: manifest.Version + 1, Segments: nextEntries}
		sortEntries(next.Segments)
		if err := commitManifest(manifestCommitParams{
			dir:            m.manifestDir,
			manifest:       next,
			retainVersions: m.opts.RetainManifestVersions,
			hooks:          m.opts.Hooks,
		}); err != nil {
			return err
		}
		manifest = next
		m.stats.HotLogAdopted += int64(adopted)
	}

	// 7. Build in-memory state from the authoritative manifest.
	m.manifest = manifest
	for _, e := range manifest.Segments {
		m.segments[e.Name] = &segmentState{
			entry: e,
			path:  filepath.Join(m.dataDir, e.Name),
			live:  true,
		}
	}
	return nil
}

func isTempName(name string) bool {
	for i := 0; i+len(tmpSuffix) <= len(name); i++ {
		if name[i:i+len(tmpSuffix)] == tmpSuffix {
			return true
		}
	}
	return false
}

func idFromDataName(name string) string {
	id := name
	if len(id) >= len(dataPrefix) && id[:len(dataPrefix)] == dataPrefix {
		id = id[len(dataPrefix):]
	}
	if len(id) >= len(dataSuffix) && id[len(id)-len(dataSuffix):] == dataSuffix {
		id = id[:len(id)-len(dataSuffix)]
	}
	return id
}

func sortEntries(entries []SegmentEntry) {
	for i := 1; i < len(entries); i++ {
		for j := i; j > 0 && entries[j-1].Name > entries[j].Name; j-- {
			entries[j-1], entries[j] = entries[j], entries[j-1]
		}
	}
}

func fileSizeCRC(path string) (int64, uint32, error) {
	f, err := os.Open(path)
	if err != nil {
		return 0, 0, err
	}
	defer f.Close()
	info, err := f.Stat()
	if err != nil {
		return 0, 0, err
	}
	hash := crc32.NewIEEE()
	if _, err := io.Copy(hash, f); err != nil {
		return 0, 0, err
	}
	return info.Size(), hash.Sum32(), nil
}
