//go:build !unix

package mvcc

import (
	"fmt"
	"os"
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
			return &fileLock{}, nil
		}
		return nil, fmt.Errorf("mvcc: open lock file: %w", err)
	}
	return &fileLock{f: f}, nil
}

func (l *fileLock) Close() error {
	if l == nil || l.f == nil {
		return nil
	}
	err := l.f.Close()
	l.f = nil
	return err
}
