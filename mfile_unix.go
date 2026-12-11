//go:build linux || darwin || freebsd || netbsd || openbsd || dragonfly || solaris || aix

package delayidx

import (
	"os"
	"syscall"
	"unsafe"
)

type mappedFile struct {
	file *os.File
	data []byte
}

func mapFile(file *os.File, size int64) (*mappedFile, error) {
	if size == 0 {
		size = 1
	}
	data, err := syscall.Mmap(int(file.Fd()), 0, int(size), syscall.PROT_READ|syscall.PROT_WRITE, syscall.MAP_SHARED)
	if err != nil {
		return nil, err
	}
	return &mappedFile{file: file, data: data}, nil
}

func (m *mappedFile) sync(end int) error {
	if len(m.data) == 0 {
		return nil
	}
	if end <= 0 {
		return nil
	}
	if end > len(m.data) {
		end = len(m.data)
	}
	page := syscall.Getpagesize()
	length := (end + page - 1) &^ (page - 1)
	if length > len(m.data) {
		length = len(m.data)
	}
	_, _, errno := syscall.Syscall(
		syscall.SYS_MSYNC,
		uintptr(unsafe.Pointer(&m.data[0])),
		uintptr(length),
		uintptr(syscall.MS_SYNC),
	)
	if errno != 0 {
		return errno
	}
	return nil
}

func (m *mappedFile) commit(start, end int) error { return nil }

func (m *mappedFile) closeMap() error {
	if m.data == nil {
		return nil
	}
	err := syscall.Munmap(m.data)
	m.data = nil
	return err
}
