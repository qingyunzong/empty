package chblock

import (
	"errors"
	"io"
)

// byteReader is a small bounded streaming buffer. It deliberately has no
// rewind or whole-input buffering; every protocol read is satisfied from the
// bounded buffer or the underlying io.Reader.
type byteReader struct {
	r      io.Reader
	buf    []byte
	head   int
	tail   int
	offset int64
}

func newByteReader(r io.Reader, cfg Config, bud *budget) (*byteReader, error) {
	size := cfg.ReaderBufferSize
	if size <= 0 {
		size = defaultReaderBufferSize
	}
	if err := bud.charge(int64(size)); err != nil {
		return nil, &ProtocolError{Code: CodeBudget, Format: FormatNative, Err: err, Message: "reader buffer exceeds memory budget"}
	}
	return newSharedByteReader(r, cfg), nil
}

func newSharedByteReader(r io.Reader, cfg Config) *byteReader {
	size := cfg.ReaderBufferSize
	if size <= 0 {
		size = defaultReaderBufferSize
	}
	return &byteReader{r: r, buf: make([]byte, size)}
}

func (q *byteReader) fill() error {
	if q.head < q.tail {
		return nil
	}
	q.head = 0
	q.tail = 0
	n, err := q.r.Read(q.buf)
	if n > 0 {
		q.tail = n
	}
	if err != nil && n == 0 {
		return err
	}
	if n == 0 {
		return io.EOF
	}
	return nil
}

func (q *byteReader) ReadByte() (byte, error) {
	if q.head == q.tail {
		if err := q.fill(); err != nil {
			return 0, err
		}
	}
	b := q.buf[q.head]
	q.head++
	q.offset++
	return b, nil
}

func (q *byteReader) PeekByte() (byte, error) {
	if q.head == q.tail {
		if err := q.fill(); err != nil {
			return 0, err
		}
	}
	return q.buf[q.head], nil
}

func (q *byteReader) readFull(p []byte) error {
	for len(p) > 0 {
		if q.head < q.tail {
			n := copy(p, q.buf[q.head:q.tail])
			q.head += n
			q.offset += int64(n)
			p = p[n:]
			continue
		}
		if err := q.fill(); err != nil {
			if errors.Is(err, io.EOF) {
				return io.ErrUnexpectedEOF
			}
			return err
		}
	}
	return nil
}

// OneByteReader feeds an underlying reader exactly one byte per Read call.
// It is the canonical equivalence harness for chunked delivery.
type OneByteReader struct {
	R io.Reader
}

func (r *OneByteReader) Read(p []byte) (int, error) {
	if len(p) == 0 {
		return 0, nil
	}
	var one [1]byte
	n, err := r.R.Read(one[:])
	if n > 0 {
		p[0] = one[0]
		return 1, nil
	}
	return 0, err
}

// ChunkReader returns at most chunkSize bytes from the underlying reader.
type ChunkReader struct {
	R         io.Reader
	ChunkSize int
}

func (r *ChunkReader) Read(p []byte) (int, error) {
	if r.ChunkSize <= 0 {
		return r.R.Read(p)
	}
	if len(p) > r.ChunkSize {
		p = p[:r.ChunkSize]
	}
	return r.R.Read(p)
}
