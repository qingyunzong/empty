//go:build !(linux || darwin || freebsd || netbsd || openbsd || dragonfly || solaris || aix)

package delayidx

import (
	"io"
	"os"
)

// mappedFile is a best-effort in-memory shadow for platforms without mmap.
// It still goes through the same checksummed WAL format.
type mappedFile struct {
	file *os.File
	data []byte
}

func mapFile(file *os.File, size int64) (*mappedFile, error) {
	if size < 1 {
		size = 1
	}
	data := make([]byte, int(size))
	if _, err := file.ReadAt(data, 0); err != nil && err != io.EOF {
		return nil, err
	}
	return &mappedFile{file: file, data: data}, nil
}

func (m *mappedFile) sync(end int) error {
	return m.file.Sync()
}

func (m *mappedFile) commit(start, end int) error {
	_, err := m.file.WriteAt(m.data[start:end], int64(start))
	return err
}

func (m *mappedFile) closeMap() error {
	return m.sync(len(m.data))
}
