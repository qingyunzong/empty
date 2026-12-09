package frame

import (
	"errors"
	"fmt"
	"io"
	"sync"
)

// Reader is a streaming OPC UA Binary frame reader. It wraps any io.Reader
// (TCP connection, pipe, or an in-memory randomly-sliced byte source) and
// reassembles frames regardless of how the underlying stream partitions bytes:
// reads may return one byte or many, and headers/frames may be split across
// any number of reads.
//
// A Reader is intended for one connection/goroutine. The returned Frames are
// independent copies and remain valid after the next Next call.
type Reader struct {
	r   io.Reader
	lim Limits
	buf []byte // unconsumed frame bytes at the front
	tmp [4096]byte
}

// NewReader creates a streaming reader with the given limits.
func NewReader(r io.Reader, limits Limits) *Reader {
	return &Reader{r: r, lim: limits.normalized()}
}

// Limits returns the normalized limits used by the reader.
func (r *Reader) Limits() Limits { return r.lim }

// Next returns the next validated frame. It returns io.EOF cleanly at the end
// of the stream when no byte remains. A partial header/frame at EOF is reported
// as an error wrapping io.ErrUnexpectedEOF / ErrTruncatedFrame. Protocol
// violations (bad combination, size over limit, malformed length prefix) are
// returned immediately; a proxy should close the channel in that case.
func (r *Reader) Next() (Frame, error) {
	for {
		for len(r.buf) < HeaderSize {
			if err := r.fill(); err != nil {
				if errors.Is(err, io.EOF) && len(r.buf) == 0 {
					return Frame{}, io.EOF
				}
				if errors.Is(err, io.EOF) {
					return Frame{}, fmt.Errorf("%w: stream ended with %d byte(s) of MessageHeader",
						io.ErrUnexpectedEOF, len(r.buf))
				}
				return Frame{}, err
			}
		}

		size := uint32(r.buf[4]) | uint32(r.buf[5])<<8 | uint32(r.buf[6])<<16 | uint32(r.buf[7])<<24
		if size < HeaderSize {
			return Frame{}, &SizeError{Size: size, Min: HeaderSize, Max: r.lim.MaxFrameSize, Kind: "small"}
		}
		if uint64(size) > uint64(r.lim.MaxFrameSize) {
			return Frame{}, &SizeError{Size: size, Min: HeaderSize, Max: r.lim.MaxFrameSize, Kind: "large"}
		}

		for len(r.buf) < int(size) {
			if err := r.fill(); err != nil {
				if errors.Is(err, io.EOF) {
					return Frame{}, fmt.Errorf("%w: declared MessageSize=%d but stream ended after %d bytes",
						ErrTruncatedFrame, size, len(r.buf))
				}
				return Frame{}, err
			}
		}

		frame, n, err := DecodeFrame(r.buf[:int(size)], r.lim)
		if err != nil {
			return Frame{}, err
		}
		r.consume(n)
		return frame.Clone(), nil
	}
}

// fill reads at least one byte into the accumulation buffer. A read returning
// bytes together with an error appends the bytes and reports nil so the caller
// can process them; the error is observed on the following fill.
func (r *Reader) fill() error {
	n, err := r.r.Read(r.tmp[:])
	if n > 0 {
		r.buf = append(r.buf, r.tmp[:n]...)
	}
	if err != nil && n == 0 {
		return err
	}
	return nil
}

// consume drops the first n bytes and compacts the buffer when a large backing
// array would otherwise be retained for tiny leftovers.
func (r *Reader) consume(n int) {
	r.buf = r.buf[n:]
	if cap(r.buf) > 64<<10 && len(r.buf) <= 64<<10 {
		leftover := append([]byte(nil), r.buf...)
		r.buf = leftover
	}
}

// ReadAll decodes every frame until EOF. It is mainly useful for tests and
// offline inspection; proxy hot paths should use Next in a loop.
func ReadAll(r io.Reader, limits Limits) ([]Frame, error) {
	rd := NewReader(r, limits)
	var frames []Frame
	for {
		f, err := rd.Next()
		if errors.Is(err, io.EOF) {
			return frames, nil
		}
		if err != nil {
			return frames, err
		}
		frames = append(frames, f)
	}
}

// Writer writes frames to an underlying io.Writer. It is safe for concurrent
// use: all encode-and-write operations are serialized by an internal mutex and
// a reusable scratch buffer. For single-goroutine use you may also use
// Codec.Encode directly.
type Writer struct {
	w       io.Writer
	codec   *Codec
	mu      sync.Mutex
	scratch []byte
}

// NewWriter creates a concurrency-safe frame writer.
func NewWriter(w io.Writer, limits Limits) *Writer {
	return &Writer{w: w, codec: NewCodec(limits)}
}

// WriteFrame validates, encodes and writes one frame. The write is atomic with
// respect to other Writer.WriteFrame callers.
func (w *Writer) WriteFrame(f Frame) error {
	w.mu.Lock()
	defer w.mu.Unlock()

	w.scratch = w.scratch[:0]
	b, err := w.codec.Append(w.scratch, f)
	if err != nil {
		return err
	}
	if _, err := w.w.Write(b); err != nil {
		return err
	}
	// Retain the backing array for the next call but keep the visible length
	// zero; Write has completed synchronously.
	w.scratch = b[:0]
	return nil
}

// Codec returns the underlying codec (useful for Append into custom buffers).
func (w *Writer) Codec() *Codec { return w.codec }

// SafeBuffer is a mutex-protected bytes sink for tests and small proxy
// buffers. Its Bytes returns a copy.
type SafeBuffer struct {
	mu  sync.Mutex
	buf []byte
}

// Write implements io.Writer.
func (b *SafeBuffer) Write(p []byte) (int, error) {
	b.mu.Lock()
	defer b.mu.Unlock()
	b.buf = append(b.buf, p...)
	return len(p), nil
}

// Bytes returns an independent copy of the accumulated bytes.
func (b *SafeBuffer) Bytes() []byte {
	b.mu.Lock()
	defer b.mu.Unlock()
	return append([]byte(nil), b.buf...)
}

// Len returns the number of accumulated bytes.
func (b *SafeBuffer) Len() int {
	b.mu.Lock()
	defer b.mu.Unlock()
	return len(b.buf)
}
