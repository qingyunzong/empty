package snapline

import (
	"encoding/json"
	"errors"
	"fmt"
	"os"
	"path/filepath"
	"regexp"
)

// On-disk layout rooted at the directory passed to Open:
//
//	<root>/
//	  segments/<segment-id>.seg   immutable data segment files
//	  snapshots/<snapshot-id>.json  atomic snapshot manifests
//
// Manifests are written via write-temp-file + fsync + atomic rename +
// directory fsync, so a crash can leave at most a stale *.tmp file behind;
// it can never leave a half-written manifest that the engine might mistake
// for committed snapshot metadata.
const (
	segmentsDirName    = "segments"
	snapshotsDirName   = "snapshots"
	segmentFileSuffix  = ".seg"
	manifestFileSuffix = ".json"
	tempFileSuffix     = ".tmp"
	manifestVersion    = 1
)

var (
	validSegmentID  = regexp.MustCompile(`^[A-Za-z0-9][A-Za-z0-9._-]{0,127}$`)
	validSnapshotID = regexp.MustCompile(`^[A-Za-z0-9][A-Za-z0-9._-]{0,127}$`)
)

// manifest is the on-disk JSON representation of a snapshot.
type manifest struct {
	Version  int         `json:"version"`
	ID       SnapshotID  `json:"id"`
	Parent   SnapshotID  `json:"parent,omitempty"`
	Segments []SegmentID `json:"segments"`
}

func validateSegmentID(id SegmentID) error {
	if !validSegmentID.MatchString(string(id)) {
		return fmt.Errorf("snapline: invalid segment id %q", id)
	}
	return nil
}

func validateSnapshotID(id SnapshotID) error {
	if !validSnapshotID.MatchString(string(id)) {
		return fmt.Errorf("snapline: invalid snapshot id %q", id)
	}
	return nil
}

func segmentPath(root string, id SegmentID) string {
	return filepath.Join(root, segmentsDirName, string(id)+segmentFileSuffix)
}

func manifestPath(root string, id SnapshotID) string {
	return filepath.Join(root, snapshotsDirName, string(id)+manifestFileSuffix)
}

// atomicWriteJSON marshals value as indented JSON and replaces dst
// atomically, flushing both the file and its parent directory to disk.
func atomicWriteJSON(dst string, value any) error {
	data, err := json.MarshalIndent(value, "", "  ")
	if err != nil {
		return err
	}
	dir := filepath.Dir(dst)
	tmp, err := os.CreateTemp(dir, "."+filepath.Base(dst)+".*-"+tempFileSuffix)
	if err != nil {
		return err
	}
	tmpName := tmp.Name()
	cleanup := true
	defer func() {
		if cleanup {
			_ = os.Remove(tmpName)
		}
	}()

	if _, err := tmp.Write(data); err != nil {
		_ = tmp.Close()
		return err
	}
	if err := tmp.Sync(); err != nil {
		_ = tmp.Close()
		return err
	}
	if err := tmp.Close(); err != nil {
		return err
	}
	if err := os.Rename(tmpName, dst); err != nil {
		return err
	}
	cleanup = false
	return syncDir(dir)
}

// removeFileAndSync deletes a file and fsyncs its parent directory so that
// the removal is durable. A missing file is treated as success because
// segment deletion must be idempotent across crashes and retries.
func removeFileAndSync(path string) (existed bool, err error) {
	err = os.Remove(path)
	if err == nil {
		if syncErr := syncDir(filepath.Dir(path)); syncErr != nil {
			return true, syncErr
		}
		return true, nil
	}
	if errors.Is(err, os.ErrNotExist) {
		return false, nil
	}
	return false, err
}

// syncDir flushes directory metadata (including renames and unlinks) to
// disk.
func syncDir(dir string) error {
	d, err := os.Open(dir)
	if err != nil {
		return err
	}
	defer d.Close()
	return d.Sync()
}

func ensureDirs(root string) error {
	for _, name := range []string{segmentsDirName, snapshotsDirName} {
		if err := os.MkdirAll(filepath.Join(root, name), 0o755); err != nil {
			return err
		}
	}
	return syncDir(root)
}

func readManifest(path string) (manifest, error) {
	data, err := os.ReadFile(path)
	if err != nil {
		return manifest{}, err
	}
	var m manifest
	if err := json.Unmarshal(data, &m); err != nil {
		return manifest{}, err
	}
	if m.Version != manifestVersion {
		return manifest{}, fmt.Errorf("snapline: unsupported manifest version %d in %s", m.Version, path)
	}
	if m.ID == "" || len(m.Segments) == 0 {
		return manifest{}, fmt.Errorf("snapline: malformed manifest %s", path)
	}
	return m, nil
}

// salvageManifestSegments best-effort extracts segment IDs from a manifest
// that failed strict parsing. It never returns an error: reconciliation
// treats the salvaged references as hints only.
func salvageManifestSegments(path string) []SegmentID {
	data, err := os.ReadFile(path)
	if err != nil {
		return nil
	}
	var loose struct {
		Segments []SegmentID `json:"segments"`
	}
	if err := json.Unmarshal(data, &loose); err != nil {
		return nil
	}
	return loose.Segments
}

func dedupeSegments(ids []SegmentID) []SegmentID {
	seen := make(map[SegmentID]struct{}, len(ids))
	out := ids[:0]
	for _, id := range ids {
		if _, ok := seen[id]; ok {
			continue
		}
		seen[id] = struct{}{}
		out = append(out, id)
	}
	return out
}
