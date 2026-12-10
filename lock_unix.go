//go:build unix

package mvcc

import (
	"fmt"
	"os"
	"syscall"
)

type fileLock struct {
	f *os.File
}

func acquireFileLock(path string, exclusive bool) (*fileLock, error) {
	flags := os.O_RDONLY
	if exclusive {
		flags = os.O_CREATE | os.O_RDWR
	}
	f, err := os.OpenFile(path, flags, 0o600)
	if err != nil {
		if !exclusive && os.IsNotExist(err) {
			// A read-only index does not create files. Without a lock file
			// there is nothing for a writer to have locked.
			return &fileLock{}, nil
		}
		return nil, fmt.Errorf("mvcc: open lock file: %w", err)
	}
	mode := syscall.LOCK_SH
	if exclusive {
		mode = syscall.LOCK_EX
	}
	if err := syscall.Flock(int(f.Fd()), mode|syscall.LOCK_NB); err != nil {
		_ = f.Close()
		return nil, fmt.Errorf("mvcc: lock %s: %w", path, err)
	}
	return &fileLock{f: f}, nil
}

func (l *fileLock) Close() error {
	if l == nil || l.f == nil {
		return nil
	}
	_ = syscall.Flock(int(l.f.Fd()), syscall.LOCK_UN)
	err := l.f.Close()
	l.f = nil
	return err
}
