package afdx

import (
	"errors"
	"io"
)

// Decoder adapts an io.Reader to the chunk-independent StreamDecoder. It uses a
// fixed-size read buffer and never reads an unbounded frame into memory before
// validating its declared length.
type Decoder struct {
	stream    *StreamDecoder
	reader    io.Reader
	readBuf   []byte
	queue     []*Record
	readerErr error
	eof       bool
}

// NewDecoder wraps r with a streaming AFDX decoder.
func NewDecoder(r io.Reader, opts ...Option) (*Decoder, error) {
	if r == nil {
		return nil, errors.New("afdx: nil reader")
	}
	stream, err := NewStreamDecoder(opts...)
	if err != nil {
		return nil, err
	}
	return &Decoder{
		stream:  stream,
		reader:  r,
		readBuf: make([]byte, DefaultReadChunkSize),
	}, nil
}

// Next returns the next record. Decode errors are returned as Record.Err;
// io.EOF is returned after Flush has emitted the final truncated rejection.
func (d *Decoder) Next() (*Record, error) {
	for len(d.queue) == 0 {
		if d.eof {
			if d.readerErr != nil {
				return nil, d.readerErr
			}
			return nil, io.EOF
		}

		n, err := d.reader.Read(d.readBuf)
		if n > 0 {
			d.queue = append(d.queue, d.stream.Feed(d.readBuf[:n])...)
		}
		if err != nil {
			if errors.Is(err, io.EOF) {
				d.queue = append(d.queue, d.stream.Flush()...)
				d.eof = true
			} else {
				d.readerErr = err
			}
		}

		if len(d.queue) > 0 {
			break
		}
		if d.readerErr != nil {
			return nil, d.readerErr
		}
	}

	record := d.queue[0]
	d.queue = d.queue[1:]
	return record, nil
}

// Decode returns the next structurally complete frame. Parse/state errors are
// returned as *DecodeError and the decoder remains usable for the next record.
// Duplicate redundancy copies are returned; use Next and Record.Dedup for
// filtering decisions.
func (d *Decoder) Decode() (*Frame, error) {
	record, err := d.Next()
	if err != nil {
		return nil, err
	}
	if record.Err != nil {
		return nil, record.Err
	}
	return record.Frame, nil
}

// Stream returns the underlying chunk decoder.
func (d *Decoder) Stream() *StreamDecoder { return d.stream }

// MemoryUsage returns the underlying decoder memory usage plus the fixed read
// buffer capacity.
func (d *Decoder) MemoryUsage() int {
	return d.stream.MemoryUsage() + cap(d.readBuf)
}
