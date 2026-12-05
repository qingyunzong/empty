package tarx

import (
	"io"
	"os"
)

// HeaderFromFileInfo builds a Header from os.FileInfo. Ownership is filled on
// Unix-like platforms when available.
func HeaderFromFileInfo(info os.FileInfo, name string) Header {
	header := Header{
		Name:    name,
		Mode:    int64(info.Mode().Perm()),
		ModTime: info.ModTime().UTC(),
		Size:    info.Size(),
	}
	if info.IsDir() {
		header.Typeflag = TypeDirectory
	} else {
		header.Typeflag = TypeRegular
	}
	fillFileOwnership(&header, info)
	return header
}

// WriteRegularPath streams a regular file from disk into the current archive.
func (w *Writer) WriteRegularPath(path, archiveName string) error {
	file, err := os.Open(path)
	if err != nil {
		return err
	}
	defer file.Close()
	info, err := file.Stat()
	if err != nil {
		return err
	}
	header := HeaderFromFileInfo(info, archiveName)
	return w.WriteEntry(header, file)
}

// WriteSparsePath scans a disk image using filesystem hole metadata when
// available and writes it as a PAX Sparse 1.0 member. The caller owns the
// Writer and must call Close after all members.
func (w *Writer) WriteSparsePath(path, archiveName string) error {
	file, err := os.Open(path)
	if err != nil {
		return err
	}
	defer file.Close()
	info, err := file.Stat()
	if err != nil {
		return err
	}
	if !info.Mode().IsRegular() {
		return &PathError{Path: path, Reason: "not a regular file"}
	}
	segments, err := ScanFileSegments(file, info.Size())
	if err != nil {
		return err
	}
	header := HeaderFromFileInfo(info, archiveName)
	header.Sparse = &SparseInfo{
		Major:    1,
		Minor:    0,
		RealSize: info.Size(),
		Segments: segments,
	}
	return w.WriteSparseEntry(header, file)
}

// PackSparseFile is a one-member convenience wrapper: it creates a Writer,
// packs path as a sparse PAX Sparse 1.0 entry and writes the EOF blocks.
func PackSparseFile(dst io.Writer, path, archiveName string) error {
	writer := NewWriter(dst)
	if err := writer.WriteSparsePath(path, archiveName); err != nil {
		return err
	}
	return writer.Close()
}

// ExtractFile is a convenience wrapper around ExtractArchive for an *os.File
// or any seekable/streaming archive reader.
func ExtractFile(archive io.Reader, root string) error {
	return ExtractArchive(archive, root)
}
