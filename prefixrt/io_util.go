package prefixrt

import (
	"bufio"
	"hash/crc32"
	"io"
)

const maxSnapshotRoutes = 1 << 28

func bufioNewWriter(w io.Writer) *bufio.Writer { return bufio.NewWriterSize(w, 1<<16) }

// hashingReader feeds every byte read through a CRC32 hasher, enabling a
// whole-file integrity check without buffering the file.
type hashingReader struct {
	r io.Reader
	h hash32
}

type hash32 interface {
	io.Writer
	Sum32() uint32
}

func newHashingReader(r io.Reader) *hashingReader {
	return &hashingReader{r: r, h: crc32.New(crcTable)}
}

func (hr *hashingReader) Read(p []byte) (int, error) {
	n, err := hr.r.Read(p)
	if n > 0 {
		hr.h.Write(p[:n])
	}
	return n, err
}
