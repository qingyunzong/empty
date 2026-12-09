package segmentpool

import (
	"os"
	"path/filepath"
	"time"
)

func syncDir(path string) error {
	f, err := os.Open(path)
	if err != nil {
		return err
	}
	defer f.Close()
	return f.Sync()
}

func bestEffortSyncDir(path string) {
	_ = syncDir(path)
}

func bestEffortRemove(path string) {
	_ = os.Remove(path)
}

func writeZeroFill(f *os.File, size int64) error {
	const chunk = 1 << 20
	buf := make([]byte, chunk)
	written := int64(0)
	for written < size {
		n := int64(chunk)
		if size-written < n {
			n = size - written
		}
		if _, err := f.WriteAt(buf[:n], written); err != nil {
			return err
		}
		written += n
	}
	return nil
}

func quarantinePath(root, name string) string {
	base := time.Now().UTC().Format("20060102T150405.000000000")
	return filepath.Join(root, "quarantine", base+"-"+name)
}

func moveToQuarantine(root, path string) (string, error) {
	dir := filepath.Join(root, "quarantine")
	if err := os.MkdirAll(dir, 0o700); err != nil {
		return "", err
	}
	dst := quarantinePath(root, filepath.Base(path))
	if err := os.Rename(path, dst); err != nil {
		return "", err
	}
	bestEffortSyncDir(dir)
	return dst, nil
}
