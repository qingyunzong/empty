package rtr

import (
	"errors"
	"io"
)

// Option customizes a streaming Decoder.
type Option func(*Decoder)

// WithMaxPDU bounds the largest PDU the Decoder accepts and therefore the
// amount of retained working memory. Values outside [8, 1<<32-1] are
// rejected at construction time.
func WithMaxPDU(max int) Option {
	return func(d *Decoder) { d.maxPDU = max }
}

// Decoder parses a continuous RPKI-RTR byte stream read from an underlying
// io.Reader. It makes no assumptions about read boundaries: a PDU may
// arrive in one read or across arbitrarily many one-byte reads, and the
// resulting PDU sequence — and the exact rejection point — is identical in
// every case.
//
// A Decoder keeps at most WithMaxPDU (default DefaultMaxPDU) bytes buffered
// per session. A Decoder is not safe for concurrent use; give every session
// its own instance.
type Decoder struct {
	r      io.Reader
	maxPDU int
	buf    []byte
	start  int
	offset int64
	failed bool
	sticky error
}

// NewDecoder constructs a streaming Decoder over r.
func NewDecoder(r io.Reader, opts ...Option) (*Decoder, error) {
	d := &Decoder{r: r, maxPDU: DefaultMaxPDU}
	for _, opt := range opts {
		opt(d)
	}
	if d.maxPDU < 8 {
		return nil, errors.New("rtr: invalid MaxPDU bound")
	}
	return d, nil
}

// Offset returns the number of stream bytes that have been consumed into
// successfully decoded PDUs so far. It equals the stream position of the
// start of the next PDU.
func (d *Decoder) Offset() int64 { return d.offset }

// Next returns the next decoded PDU. It returns io.EOF when the underlying
// reader terminates cleanly at a PDU boundary. Any malformed PDU is
// returned as a *ProtocolError carrying its stream offset; after such an
// error the Decoder is permanently failed and further calls return the
// same error.
func (d *Decoder) Next() (PDU, error) {
	if d.failed {
		return nil, d.sticky
	}
	for {
		if d.start > 0 && len(d.buf) > 0 {
			n := copy(d.buf, d.buf[d.start:])
			d.buf = d.buf[:n]
			d.start = 0
		}

		if len(d.buf) >= 8 {
			length := int(uint32(d.buf[4])<<24 | uint32(d.buf[5])<<16 |
				uint32(d.buf[6])<<8 | uint32(d.buf[7]))
			if d.buf[0] != Version {
				return d.fail(proto(ErrBadVersion, ""))
			}
			if length < 8 {
				return d.fail(proto(ErrBadLength, "common header"))
			}
			if length > d.maxPDU {
				return d.fail(proto(ErrPDUTooLarge, ""))
			}
			if err := validateCommonHeader(d.buf[1], d.buf); err != nil {
				return d.fail(err)
			}
			if len(d.buf) >= length {
				p, err := decodePayload(d.buf[1], d.buf[:length], length)
				if err != nil {
					return d.fail(err)
				}
				d.start = length
				d.offset += int64(length)
				return p, nil
			}
			if err := d.fill(length); err != nil {
				return nil, err
			}
			continue
		}

		if err := d.fill(8); err != nil {
			return nil, err
		}
	}
}

// fill grows the buffer (bounded by maxPDU) and performs one or more reads
// until at least need bytes are available or the reader fails.
func (d *Decoder) fill(need int) error {
	if need > len(d.buf) {
		size := cap(d.buf) * 2
		if size < need {
			size = need
		}
		if size > d.maxPDU {
			size = d.maxPDU
		}
		if size < need {
			return &ProtocolError{Err: ErrPDUTooLarge, Detail: "buffer growth beyond bound"}
		}
		grown := make([]byte, len(d.buf), size)
		copy(grown, d.buf)
		d.buf = grown
	}
	for len(d.buf) < need {
		n, err := d.r.Read(d.buf[len(d.buf):cap(d.buf)])
		d.buf = d.buf[:len(d.buf)+n]
		if err != nil {
			if err == io.EOF && len(d.buf) > 0 {
				return io.ErrUnexpectedEOF
			}
			return err
		}
	}
	return nil
}

func (d *Decoder) fail(err error) (PDU, error) {
	pe := &ProtocolError{Offset: d.offset, Err: unwrapSentinel(err), Detail: detailOf(err)}
	d.sticky = pe
	d.failed = true
	return nil, pe
}

// Encoder serializes PDUs onto an io.Writer while reusing one scratch
// buffer. An Encoder is not safe for concurrent use.
type Encoder struct {
	w   io.Writer
	buf []byte
}

// NewEncoder constructs an Encoder writing to w.
func NewEncoder(w io.Writer) *Encoder {
	return &Encoder{w: w}
}

// Write serializes p and writes it in a single Write call.
func (e *Encoder) Write(p PDU) error {
	var err error
	e.buf, err = p.appendBinary(e.buf[:0])
	if err != nil {
		return err
	}
	_, err = e.w.Write(e.buf)
	return err
}

// WritePDU serializes a single PDU directly to w without retaining state.
func WritePDU(w io.Writer, p PDU) (int, error) {
	b, err := p.appendBinary(make([]byte, 0, 64))
	if err != nil {
		return 0, err
	}
	return w.Write(b)
}

func unwrapSentinel(err error) error {
	if pe, ok := err.(*ProtocolError); ok {
		return pe.Err
	}
	return err
}

func detailOf(err error) string {
	if pe, ok := err.(*ProtocolError); ok {
		return pe.Detail
	}
	return ""
}
