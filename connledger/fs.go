package connledger

import (
	"errors"
	"fmt"
	"os"
	"path/filepath"
	"sort"
	"strings"
	"syscall"
)

const (
	segmentPrefix  = "wal-"
	snapshotPrefix = "snap-"
	lockFileName   = "LOCK"
	tmpSuffix      = ".tmp"
)

func segmentFile(id int, seq uint64) string {
	return fmt.Sprintf("%s%04d-%012d.log", segmentPrefix, id, seq)
}

func snapshotFile(id int) string {
	return fmt.Sprintf("%s%04d.bin", snapshotPrefix, id)
}

// openSegment creates or opens an append-only segment for writing.
func openSegment(path string) (*os.File, error) {
	return os.OpenFile(path, os.O_CREATE|os.O_WRONLY|os.O_APPEND, 0o600)
}

// readSegment fully reads a segment for replay.
func readSegment(path string) ([]byte, error) {
	return os.ReadFile(path)
}

// atomicWriteFile writes data to path via a temp file, fsync, rename and a
// directory fsync, so readers never observe a half-written target.
func atomicWriteFile(path string, data []byte) error {
	dir := filepath.Dir(path)
	tmp, err := os.CreateTemp(dir, ".snap-*"+tmpSuffix)
	if err != nil {
		return err
	}
	tmpName := tmp.Name()
	cleanup := func() { _ = os.Remove(tmpName) }

	if _, err := tmp.Write(data); err != nil {
		_ = tmp.Close()
		cleanup()
		return err
	}
	if err := tmp.Sync(); err != nil {
		_ = tmp.Close()
		cleanup()
		return err
	}
	if err := tmp.Close(); err != nil {
		cleanup()
		return err
	}
	if err := os.Rename(tmpName, path); err != nil {
		cleanup()
		return err
	}
	return syncDir(dir)
}

// syncDir fsyncs a directory so that renames/unlinks are durable. On platforms
// without directory fsync support it is a best-effort no-op.
func syncDir(dir string) error {
	d, err := os.Open(dir)
	if err != nil {
		return err
	}
	defer d.Close()
	if err := d.Sync(); err != nil && !errors.Is(err, syscall.EINVAL) {
		return err
	}
	return nil
}

// listSegmentSeqs returns the sorted segment sequence numbers belonging to a
// shard in dir.
func listSegmentSeqs(dir string, id int) ([]uint64, error) {
	prefix := fmt.Sprintf("%s%04d-", segmentPrefix, id)
	entries, err := os.ReadDir(dir)
	if err != nil {
		return nil, err
	}
	var seqs []uint64
	for _, e := range entries {
		name := e.Name()
		if !strings.HasPrefix(name, prefix) || !strings.HasSuffix(name, ".log") {
			continue
		}
		var seq uint64
		body := strings.TrimSuffix(strings.TrimPrefix(name, prefix), ".log")
		if _, err := fmt.Sscanf(body, "%d", &seq); err != nil {
			continue
		}
		seqs = append(seqs, seq)
	}
	sort.Slice(seqs, func(i, j int) bool { return seqs[i] < seqs[j] })
	return seqs, nil
}

// lockedFile is an exclusive process-level lock on the ledger directory.
type lockedFile struct {
	f *os.File
}

// acquireLock takes a non-blocking exclusive flock so two processes can never
// open the same ledger concurrently.
func acquireLock(dir string) (*lockedFile, error) {
	path := filepath.Join(dir, lockFileName)
	f, err := os.OpenFile(path, os.O_CREATE|os.O_RDWR, 0o600)
	if err != nil {
		return nil, err
	}
	if err := syscall.Flock(int(f.Fd()), syscall.LOCK_EX|syscall.LOCK_NB); err != nil {
		_ = f.Close()
		if errors.Is(err, syscall.EWOULDBLOCK) {
			return nil, ErrLocked
		}
		return nil, err
	}
	return &lockedFile{f: f}, nil
}

func (l *lockedFile) release() error {
	if l == nil || l.f == nil {
		return nil
	}
	err1 := syscall.Flock(int(l.f.Fd()), syscall.LOCK_UN)
	err2 := l.f.Close()
	l.f = nil
	if err1 != nil {
		return err1
	}
	return err2
}

// removeTempFiles deletes crash leftovers from interrupted atomic writes.
func removeTempFiles(dir string) error {
	entries, err := os.ReadDir(dir)
	if err != nil {
		return err
	}
	for _, e := range entries {
		if strings.HasSuffix(e.Name(), tmpSuffix) || strings.HasPrefix(e.Name(), ".snap-") {
			_ = os.Remove(filepath.Join(dir, e.Name()))
		}
	}
	return nil
}
