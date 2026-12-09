package flipcommit

import (
	"os"
	"path/filepath"
	"strconv"
	"strings"
	"time"
)

// Cleanup reaps half-finished artifacts that cannot belong to any committed
// transaction:
//
//   - everything under staging/ (aborted or crashed build directories);
//   - atomic-write temp files (*.tmp / .<name>.tmp-*);
//   - manifests/manifest-<v>.json whose version has no committed record;
//   - tables/ files not referenced by the latest committed manifest
//     (retired old tables and shards published by aborted transactions).
//
// The engine holds the exclusive directory flock, so no live transaction
// can be producing these files. With Config.Quarantine the orphans are
// moved under trash/<category>/ instead of being unlinked.
func (e *Engine) cleanupLocked() (CleanupReport, error) {
	report := CleanupReport{}
	if err := e.faults.Cut(CutCleanup); err != nil {
		return report, err
	}

	committedVersions := map[uint64]bool{0: true}
	for _, rec := range e.commits {
		committedVersions[rec.Version] = true
	}
	livePaths := make(map[string]bool)
	if e.current != nil {
		for _, shard := range e.current.Shards {
			livePaths[shard.Path] = true
		}
	}

	// 1. Entire staging area: every txn-* directory is a half-product.
	stagingDir := e.rootPath(dirStaging)
	if entries, err := os.ReadDir(stagingDir); err == nil {
		for _, entry := range entries {
			src := filepath.Join(stagingDir, entry.Name())
			report.RemovedStagingDirs = append(report.RemovedStagingDirs, relToRoot(e.root, src))
			if err := e.removeOrQuarantine(src, "staging", &report); err != nil {
				return report, err
			}
		}
	} else if !os.IsNotExist(err) {
		return report, err
	}

	// 2. Stray atomic-write temp files anywhere under the root.
	err := filepath.WalkDir(e.root, func(path string, entry os.DirEntry, walkErr error) error {
		if walkErr != nil {
			return nil
		}
		if entry.IsDir() {
			if path == e.rootPath(dirTrash) {
				return filepath.SkipDir
			}
			return nil
		}
		name := entry.Name()
		isTemp := strings.HasSuffix(name, ".tmp") ||
			(strings.HasPrefix(name, ".") && strings.Contains(name, ".tmp-"))
		if !isTemp {
			return nil
		}
		report.RemovedTempFiles = append(report.RemovedTempFiles, relToRoot(e.root, path))
		return e.removeOrQuarantine(path, "temp", &report)
	})
	if err != nil {
		return report, err
	}

	// 3. Unreferenced immutable manifest payloads.
	manifestsDir := e.rootPath(dirManifests)
	if entries, err := os.ReadDir(manifestsDir); err == nil {
		for _, entry := range entries {
			if entry.IsDir() {
				continue
			}
			name := entry.Name()
			if name == fileManifestPointer {
				continue
			}
			if strings.HasPrefix(name, manifestFilePrefix) && strings.HasSuffix(name, manifestFileSuffix) {
				version, ok := parseManifestVersion(name)
				if ok && committedVersions[version] {
					continue
				}
				src := filepath.Join(manifestsDir, name)
				report.RemovedOrphanManifests = append(report.RemovedOrphanManifests, relToRoot(e.root, src))
				if err := e.removeOrQuarantine(src, "manifest", &report); err != nil {
					return report, err
				}
			}
		}
	} else if !os.IsNotExist(err) {
		return report, err
	}

	// 4. Table artifacts not referenced by the current manifest.
	tablesDir := e.rootPath(dirTables)
	if entries, err := os.ReadDir(tablesDir); err == nil {
		for _, entry := range entries {
			if entry.IsDir() {
				continue
			}
			rel := filepath.ToSlash(filepath.Join(dirTables, entry.Name()))
			if livePaths[rel] {
				continue
			}
			src := filepath.Join(tablesDir, entry.Name())
			report.RemovedOrphanTables = append(report.RemovedOrphanTables, rel)
			if err := e.removeOrQuarantine(src, "table", &report); err != nil {
				return report, err
			}
		}
	} else if !os.IsNotExist(err) {
		return report, err
	}

	// Best-effort directory durability for the removals.
	_ = syncDir(manifestsDir)
	_ = syncDir(tablesDir)
	return report, nil
}

func (e *Engine) removeOrQuarantine(src, category string, report *CleanupReport) error {
	if !e.cfg.Quarantine {
		return os.RemoveAll(src)
	}
	quarantineDir := e.rootPath(dirTrash, category)
	if err := os.MkdirAll(quarantineDir, 0o755); err != nil {
		return err
	}
	dst := filepath.Join(quarantineDir,
		strconv.FormatInt(time.Now().UnixNano(), 10)+"-"+filepath.Base(src))
	if err := os.Rename(src, dst); err != nil {
		if os.IsNotExist(err) {
			return nil
		}
		return err
	}
	report.Quarantined = append(report.Quarantined, relToRoot(e.root, dst))
	return nil
}

func parseManifestVersion(name string) (uint64, bool) {
	body := strings.TrimPrefix(name, manifestFilePrefix)
	body = strings.TrimSuffix(body, manifestFileSuffix)
	version, err := strconv.ParseUint(body, 10, 64)
	if err != nil {
		return 0, false
	}
	return version, true
}
