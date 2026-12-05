package tarx

import (
	"errors"
	"io"
	"os"
	"path/filepath"
)

// ExtractArchive reads a tar stream and extracts every regular, directory,
// symlink and link member beneath root. Archive names are validated against
// path traversal before any filesystem operation.
func ExtractArchive(r io.Reader, root string) error {
	reader := NewReader(r)
	for {
		entry, err := reader.Next()
		if errors.Is(err, io.EOF) {
			return nil
		}
		if err != nil {
			return err
		}
		if err := entry.ExtractTo(root); err != nil {
			return err
		}
	}
}

// ExtractTo extracts one entry into root using its decoded logical name.
func (e *Entry) ExtractTo(root string) error {
	target, err := SafeJoin(root, e.Header.Name)
	if err != nil {
		return err
	}
	perm := os.FileMode(e.Header.Mode) & 0o777
	if perm == 0 {
		perm = 0o644
	}

	switch e.Header.Typeflag {
	case TypeDirectory:
		if err := os.MkdirAll(target, perm|0o700); err != nil {
			return err
		}
		return applyTimes(target, e.Header)

	case TypeSymlink:
		if err := os.MkdirAll(filepath.Dir(target), 0o755); err != nil {
			return err
		}
		if err := removeExistingPath(target); err != nil {
			return err
		}
		if err := os.Symlink(e.Header.LinkName, target); err != nil {
			return err
		}
		return nil

	case TypeLink:
		linkTarget, err := SafeJoin(root, e.Header.LinkName)
		if err != nil {
			return err
		}
		if err := os.MkdirAll(filepath.Dir(target), 0o755); err != nil {
			return err
		}
		if err := removeExistingPath(target); err != nil {
			return err
		}
		return os.Link(linkTarget, target)

	case TypeCharDevice, TypeBlockDevice, TypeFIFO, TypeContiguous:
		// Device-node creation requires privileges and is outside the image
		// backup streaming contract. Regular data members are the supported
		// extraction path.
		return nil

	default:
		if e.Sparse != nil {
			return e.extractSparseFile(target, perm)
		}
		return e.extractRegularFile(target, perm)
	}
}

func (e *Entry) extractRegularFile(target string, perm os.FileMode) error {
	if err := os.MkdirAll(filepath.Dir(target), 0o755); err != nil {
		return err
	}
	file, err := os.OpenFile(target, os.O_CREATE|os.O_WRONLY|os.O_TRUNC, perm)
	if err != nil {
		return err
	}
	closeWithError := true
	defer func() {
		if closeWithError {
			_ = file.Close()
		}
	}()
	source, err := e.Open()
	if err != nil {
		return err
	}
	defer source.Close()
	if _, err := io.CopyBuffer(file, source, make([]byte, 32*1024)); err != nil {
		return err
	}
	if err := file.Close(); err != nil {
		closeWithError = false
		return err
	}
	closeWithError = false
	if err := os.Chmod(target, perm); err != nil {
		return err
	}
	return applyTimes(target, e.Header)
}

func (e *Entry) extractSparseFile(target string, perm os.FileMode) error {
	if err := os.MkdirAll(filepath.Dir(target), 0o755); err != nil {
		return err
	}
	file, err := os.OpenFile(target, os.O_CREATE|os.O_WRONLY|os.O_TRUNC, perm)
	if err != nil {
		return err
	}
	closed := false
	defer func() {
		if !closed {
			_ = file.Close()
		}
	}()

	for _, segment := range e.Sparse.Segments {
		if _, err := file.Seek(segment.Offset, io.SeekStart); err != nil {
			return err
		}
		if _, err := io.CopyN(file, e.r.cr, segment.Length); err != nil {
			return err
		}
	}
	if err := file.Truncate(e.Header.Size); err != nil {
		return err
	}
	if err := file.Close(); err != nil {
		return err
	}
	closed = true
	if err := os.Chmod(target, perm); err != nil {
		return err
	}
	return applyTimes(target, e.Header)
}

func applyTimes(target string, header *Header) error {
	if header.ModTime.IsZero() {
		return nil
	}
	access := header.AccessTime
	if access.IsZero() {
		access = header.ModTime
	}
	return os.Chtimes(target, access, header.ModTime)
}

func removeExistingPath(target string) error {
	if _, err := os.Lstat(target); err != nil {
		if os.IsNotExist(err) {
			return nil
		}
		return err
	}
	return os.RemoveAll(target)
}
