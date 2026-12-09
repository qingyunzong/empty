//go:build !linux && !darwin && !freebsd && !netbsd && !openbsd && !dragonfly

package segmentpool

import "os"

// dirLock fallback for platforms without flock. The exclusive-create marker
// is removed on Close; a stale marker after a crash must be removed by the
// operator. Unix builds use flock instead and do not have this limitation.
type dirLock struct {
	file *os.File
}

func acquireRootLock(path string) (*dirLock, error) {
	f, err := os.OpenFile(path, os.O_CREATE|os.O_EXCL|os.O_RDWR, 0o600)
	if err != nil {
		if os.IsExist(err) {
			return nil, ErrLocked
		}
		return nil, err
	}
	return &dirLock{file: f}, nil
}

func (l *dirLock) release() error {
	if l == nil || l.file == nil {
		return nil
	}
	name := l.file.Name()
	errClose := l.file.Close()
	_ = os.Remove(name)
	l.file = nil
	return errClose
}
