package deletion

import (
	"io"
	"os"
	"sync"
)

// tornWALFile wraps a live WAL and shortens the first N writes, modeling a
// power cut that lands in the middle of an append. The short bytes really
// exist on disk (the underlying file is O_APPEND), so recovery must detect
// and truncate the partial frame.
type tornWALFile struct {
	WALFile
	cfg *tornConfig
}

func (f *tornWALFile) Write(p []byte) (int, error) {
	cfg := f.cfg
	cfg.mu.Lock()
	frame := len(p) >= recHeader
	active := false
	if frame {
		cfg.frames++
		if cfg.tearAt > 0 && cfg.frames == cfg.tearAt {
			active = true
		}
		if cfg.tearAt == 0 && cfg.remaining > 0 {
			active = true
			cfg.remaining--
		}
	}
	cfg.mu.Unlock()
	if active && len(p) > cfg.drop {
		if _, err := f.WALFile.Write(p[:len(p)-cfg.drop]); err != nil {
			return 0, err
		}
		// The short frame already landed on disk; report an I/O failure as a
		// dying process would, so the caller faults while recovery sees a tear.
		return 0, io.ErrClosedPipe
	}
	return f.WALFile.Write(p)
}

type tornConfig struct {
	mu        sync.Mutex
	frames    int
	tearAt    int // 1-based frame ordinal; 0 means tear the first `remaining` frames
	remaining int
	drop      int
}

// tornWALFactory returns an OpenWAL option that tears frame number tearAt
// (1-based across handle reopens), dropping its last `drop` bytes.
func tornWALFactory(tearAt, drop int) func(string, int, os.FileMode) (WALFile, error) {
	cfg := &tornConfig{tearAt: tearAt, drop: drop}
	return func(name string, flag int, perm os.FileMode) (WALFile, error) {
		f, err := os.OpenFile(name, flag, perm)
		if err != nil {
			return nil, err
		}
		return &tornWALFile{WALFile: f, cfg: cfg}, nil
	}
}
