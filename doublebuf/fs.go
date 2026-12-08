package doublebuf

import (
	"os"
	"path/filepath"
	"sort"
)

// FS is the storage substrate used by the flusher and recovery. Test code can
// inject a fault-simulating implementation; production uses OSFS.
type FS interface {
	// MkdirAll creates the store directory and any missing parents.
	MkdirAll(path string) error
	// List returns the sorted base names inside a directory.
	List(path string) ([]string, error)
	// ReadAll returns the full contents of a file.
	ReadAll(path string) ([]byte, error)
	// OpenAppend opens (creating if needed) a file for appending.
	OpenAppend(path string) (WALFile, error)
	// Remove deletes a file.
	Remove(path string) error
}

// WALFile is a sequentially appended, explicitly synced log file.
type WALFile interface {
	// Append writes the full payload before returning.
	Append(p []byte) error
	// Sync flushes buffered writes to the durability boundary.
	Sync() error
	// Close releases the handle.
	Close() error
}

// OSFS is the default, real-filesystem implementation.
type OSFS struct{}

func (OSFS) MkdirAll(path string) error { return os.MkdirAll(path, 0o755) }

func (OSFS) List(path string) ([]string, error) {
	entries, err := os.ReadDir(path)
	if err != nil {
		if os.IsNotExist(err) {
			return nil, nil
		}
		return nil, err
	}
	names := make([]string, 0, len(entries))
	for _, e := range entries {
		if !e.IsDir() {
			names = append(names, e.Name())
		}
	}
	sort.Strings(names)
	return names, nil
}

func (OSFS) ReadAll(path string) ([]byte, error) { return os.ReadFile(path) }

func (OSFS) OpenAppend(path string) (WALFile, error) {
	f, err := os.OpenFile(path, os.O_CREATE|os.O_WRONLY|os.O_APPEND, 0o644)
	if err != nil {
		return nil, err
	}
	return &osWALFile{f: f}, nil
}

func (OSFS) Remove(path string) error { return os.Remove(path) }

type osWALFile struct {
	f *os.File
}

func (w *osWALFile) Append(p []byte) error {
	for len(p) > 0 {
		n, err := w.f.Write(p)
		if err != nil {
			return err
		}
		p = p[n:]
	}
	return nil
}

func (w *osWALFile) Sync() error  { return w.f.Sync() }
func (w *osWALFile) Close() error { return w.f.Close() }

// join joins store-relative paths using the OS separator.
func join(parts ...string) string { return filepath.Join(parts...) }
