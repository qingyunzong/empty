package progress

import (
	"errors"
	"fmt"
	"os"
	"syscall"
	"unsafe"
)

// walMapChunk is the mapping growth granularity. Each frame is 40 bytes, so
// one chunk holds more than 26,000 updates.
const walMapChunk = 1 << 20

// walLog is a memory-mapped append-only WAL. Appending is a memory copy and
// therefore avoids a write(2) syscall per progress update. The mapping is
// shared with the kernel page cache, so frames already appended survive
// process SIGKILL. sync/close flush dirty pages for power-loss durability.
type walLog struct {
	file   *os.File
	data   []byte
	offset int64
}

func newWALLog(f *os.File, validOffset int64) (*walLog, error) {
	info, err := f.Stat()
	if err != nil {
		return nil, fmt.Errorf("stat mapped WAL: %w", err)
	}

	size := info.Size()
	if size < walMapChunk {
		if err := f.Truncate(walMapChunk); err != nil {
			return nil, fmt.Errorf("grow mapped WAL: %w", err)
		}
		size = walMapChunk
	}

	data, err := syscall.Mmap(int(f.Fd()), 0, int(size), syscall.PROT_READ|syscall.PROT_WRITE, syscall.MAP_SHARED)
	if err != nil {
		return nil, fmt.Errorf("mmap WAL: %w", err)
	}
	return &walLog{file: f, data: data, offset: validOffset}, nil
}

func (w *walLog) append(seq uint64, r Range) error {
	needed := w.offset + walFrameSize
	if needed > int64(len(w.data)) {
		if err := w.grow(needed); err != nil {
			return err
		}
	}
	dst := w.data[w.offset : w.offset+walFrameSize]
	encodeIntervalFrameInto(seq, r, dst)
	w.offset = needed
	return nil
}

func (w *walLog) grow(minSize int64) error {
	if err := syscall.Munmap(w.data); err != nil {
		return fmt.Errorf("unmap WAL before growth: %w", err)
	}

	size := int64(len(w.data))
	for size < minSize {
		size += walMapChunk
	}
	if err := w.file.Truncate(size); err != nil {
		return fmt.Errorf("extend mapped WAL: %w", err)
	}

	data, err := syscall.Mmap(int(w.file.Fd()), 0, int(size), syscall.PROT_READ|syscall.PROT_WRITE, syscall.MAP_SHARED)
	if err != nil {
		return fmt.Errorf("remap grown WAL: %w", err)
	}
	w.data = data
	return nil
}

func (w *walLog) sync() error {
	if len(w.data) > 0 {
		if err := msyncWAL(w.data); err != nil {
			return fmt.Errorf("msync WAL: %w", err)
		}
	}
	if err := w.file.Sync(); err != nil {
		return fmt.Errorf("sync WAL file: %w", err)
	}
	return nil
}

// reset discards the WAL after a snapshot has been durably replaced.
func (w *walLog) reset() error {
	if err := syscall.Munmap(w.data); err != nil {
		return fmt.Errorf("unmap WAL before reset: %w", err)
	}
	if err := w.file.Truncate(0); err != nil {
		return fmt.Errorf("truncate compacted WAL: %w", err)
	}
	if _, err := w.file.Seek(0, 0); err != nil {
		return fmt.Errorf("reposition compacted WAL: %w", err)
	}
	if err := w.file.Truncate(walMapChunk); err != nil {
		return fmt.Errorf("allocate compacted WAL mapping: %w", err)
	}

	data, err := syscall.Mmap(int(w.file.Fd()), 0, walMapChunk, syscall.PROT_READ|syscall.PROT_WRITE, syscall.MAP_SHARED)
	if err != nil {
		return fmt.Errorf("map compacted WAL: %w", err)
	}
	w.data = data
	w.offset = 0
	return w.file.Sync()
}

func (w *walLog) close() error {
	var errs []error
	if w.data != nil {
		if err := w.sync(); err != nil {
			errs = append(errs, err)
		}
		_ = syscall.Munmap(w.data)
		w.data = nil
	}
	if w.file != nil {
		if err := w.file.Truncate(w.offset); err != nil {
			errs = append(errs, err)
		}
		if err := w.file.Sync(); err != nil {
			errs = append(errs, err)
		}
		if err := w.file.Close(); err != nil {
			errs = append(errs, err)
		}
		w.file = nil
	}
	return errors.Join(errs...)
}

func msyncWAL(data []byte) error {
	if len(data) == 0 {
		return nil
	}
	_, _, errno := syscall.Syscall(
		syscall.SYS_MSYNC,
		uintptr(unsafe.Pointer(&data[0])),
		uintptr(len(data)),
		uintptr(syscall.MS_SYNC),
	)
	if errno != 0 {
		return errno
	}
	return nil
}
