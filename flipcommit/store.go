package flipcommit

import (
	"crypto/sha256"
	"encoding/hex"
	"encoding/json"
	"io"
	"os"
	"path/filepath"
	"syscall"
)

// On-disk layout under the engine root:
//
//	LOCK                          exclusive flock owner
//	flip.log                      checksummed atomic flip frames (WAL)
//	manifests/MANIFEST            atomic pointer -> manifest-<version>.json
//	manifests/manifest-000...N.json  immutable full manifest payloads
//	hist/HISTOGRAM                atomic global distribution snapshot
//	staging/txn-<id>/             half-built shard artifacts
//	tables/                       published live and retired table files
//	trash/                        optional quarantine of reaped orphans
const (
	fileLog             = "flip.log"
	fileLock            = "LOCK"
	dirManifests        = "manifests"
	dirHist             = "hist"
	dirStaging          = "staging"
	dirTables           = "tables"
	dirTrash            = "trash"
	fileManifestPointer = "MANIFEST"
	fileHistPointer     = "HISTOGRAM"
	manifestFilePrefix  = "manifest-"
	manifestFileSuffix  = ".json"
)

func ensureLayout(root string) error {
	for _, dir := range []string{dirManifests, dirHist, dirStaging, dirTables, dirTrash} {
		if err := os.MkdirAll(filepath.Join(root, dir), 0o755); err != nil {
			return err
		}
	}
	// Persist the root directory entries so the layout itself survives
	// a real power loss before any child directory is fsynced.
	return syncDir(root)
}

func acquireLock(root string) (*os.File, error) {
	lockPath := filepath.Join(root, fileLock)
	file, err := os.OpenFile(lockPath, os.O_CREATE|os.O_RDWR, 0o644)
	if err != nil {
		return nil, err
	}
	if err := syscall.Flock(int(file.Fd()), syscall.LOCK_EX|syscall.LOCK_NB); err != nil {
		_ = file.Close()
		if err == syscall.EWOULDBLOCK {
			return nil, ErrLocked
		}
		return nil, err
	}
	return file, nil
}

func syncDir(dir string) error {
	dirFile, err := os.Open(dir)
	if err != nil {
		return err
	}
	defer dirFile.Close()
	return dirFile.Sync()
}

func marshalIndent(value any) ([]byte, error) {
	return json.MarshalIndent(value, "", "  ")
}

// atomicWriteFile writes data to a temp file in the destination directory,
// fsyncs it, renames it into place and fsyncs the directory so the rename
// is durable.
func atomicWriteFile(path string, data []byte, perm os.FileMode) error {
	dir := filepath.Dir(path)
	if err := os.MkdirAll(dir, 0o755); err != nil {
		return err
	}
	tmp, err := os.CreateTemp(dir, "."+filepath.Base(path)+".tmp-*")
	if err != nil {
		return err
	}
	tmpName := tmp.Name()
	abort := func() {
		_ = tmp.Close()
		_ = os.Remove(tmpName)
	}
	if _, err := tmp.Write(data); err != nil {
		abort()
		return err
	}
	if err := tmp.Sync(); err != nil {
		abort()
		return err
	}
	if err := tmp.Chmod(perm); err != nil {
		abort()
		return err
	}
	if err := tmp.Close(); err != nil {
		_ = os.Remove(tmpName)
		return err
	}
	if err := os.Rename(tmpName, path); err != nil {
		_ = os.Remove(tmpName)
		return err
	}
	return syncDir(dir)
}

func atomicWriteJSON(path string, value any) error {
	data, err := marshalIndent(value)
	if err != nil {
		return err
	}
	return atomicWriteFile(path, data, 0o644)
}

// hashFile returns the SHA-256 hex digest and size of a file after fsyncing
// its contents.
func hashFile(path string) (digest string, size int64, err error) {
	file, err := os.Open(path)
	if err != nil {
		return "", 0, err
	}
	defer file.Close()
	hasher := sha256.New()
	size, err = io.Copy(hasher, file)
	if err != nil {
		return "", 0, err
	}
	if err := file.Sync(); err != nil {
		return "", 0, err
	}
	return hex.EncodeToString(hasher.Sum(nil)), size, nil
}

func relToRoot(root, absPath string) string {
	rel, err := filepath.Rel(root, absPath)
	if err != nil {
		return filepath.ToSlash(absPath)
	}
	return filepath.ToSlash(rel)
}

func cloneU64(in []uint64) []uint64 {
	if in == nil {
		return nil
	}
	out := make([]uint64, len(in))
	copy(out, in)
	return out
}

func cloneManifest(in Manifest) Manifest {
	out := in
	out.Shards = make([]Shard, len(in.Shards))
	for i, shard := range in.Shards {
		shard.Counts = cloneU64(shard.Counts)
		out.Shards[i] = shard
	}
	return out
}

func cloneHistogram(in Histogram) Histogram {
	return Histogram{Version: in.Version, Buckets: cloneU64(in.Buckets)}
}

func equalU64(a, b []uint64) bool {
	if len(a) != len(b) {
		return false
	}
	for i := range a {
		if a[i] != b[i] {
			return false
		}
	}
	return true
}

// signedDiff returns a-b per bucket as signed deltas.
func signedDiff(a, b []uint64) []int64 {
	out := make([]int64, len(a))
	for i := range a {
		out[i] = int64(a[i]) - int64(b[i])
	}
	return out
}

func addInto(dst []uint64, src []uint64) {
	for i := range src {
		dst[i] += src[i]
	}
}
