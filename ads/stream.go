// Package ads implements a streaming codec for Beckhoff ADS/AMS over TCP
// (TwinCAT AMS/TCP, the protocol on TCP port 48898).
//
// The package is safe against malformed or hostile input: reserved header
// fields, conflicting outer/inner lengths, oversized length declarations,
// truncated network identifiers and illegal state flags are rejected with
// typed errors instead of panics. Decoder bounds the buffered bytes of every
// connection to a configurable limit (DefaultMaxPayload, 4 MiB), so a peer can
// never trigger unbounded memory pre-allocation.
package ads

import (
	"errors"
	"io"
	"sync"
)

// Option configures a Decoder or Encoder.
type Option func(*Decoder)

type limitConfig struct{ maxPayload int }

func buildLimit(opts []Option) limitConfig {
	d := &Decoder{maxPayload: DefaultMaxPayload}
	for _, opt := range opts {
		opt(d)
	}
	return limitConfig{maxPayload: d.maxPayload}
}

// WithMaxPayload sets the maximum number of buffered bytes per connection and
// the maximum accepted declared payload length. Values <= 0 fall back to
// DefaultMaxPayload.
func WithMaxPayload(limit int) Option {
	return func(d *Decoder) {
		if limit > 0 {
			d.maxPayload = limit
		}
	}
}

// Decoder reads AMS/TCP frames from a byte stream. It transparently handles
// half packets (fragmentation) and sticky packets (multiple frames coalesced
// in one read) while never buffering more than the configured limit.
type Decoder struct {
	r          io.Reader
	maxPayload int

	buf      []byte
	start    int   // start of unconsumed data within buf
	end      int   // end of valid data within buf
	consumed int64 // total bytes already consumed from the stream
	poisoned bool
}

// NewDecoder creates a stream decoder over r.
func NewDecoder(r io.Reader, opts ...Option) *Decoder {
	cfg := buildLimit(opts)
	return &Decoder{r: r, maxPayload: cfg.maxPayload}
}

// Offset returns the number of stream bytes consumed so far. It is the byte
// position of the next frame and, when Next returns an error, equals the start
// offset of the offending frame.
func (d *Decoder) Offset() int64 {
	return d.consumed
}

// MaxPayload returns the configured buffer/payload limit.
func (d *Decoder) MaxPayload() int { return d.maxPayload }

// frameLimit is the maximum whole-frame size: the 6-byte leading header plus
// the declared AMS length, which itself is bounded by maxPayload.
func (d *Decoder) frameLimit() int64 {
	return int64(d.maxPayload) + tcpHeaderLen
}

// Next returns the next complete frame, or an error. After the first error the
// decoder is poisoned and every subsequent call returns ErrStreamPoisoned.
func (d *Decoder) Next() (*Frame, error) {
	if d.poisoned {
		return nil, ErrStreamPoisoned
	}

	for {
		// Try to parse a complete frame from the buffered bytes.
		if d.end-d.start >= tcpHeaderLen+dataLenFieldLen {
			declared := int64(le.Uint32(d.buf[d.start+6:]))
			frameLen := declared + tcpHeaderLen
			if frameLen > d.frameLimit() {
				return d.fail(ErrTooLarge)
			}
			if int64(d.end-d.start) >= frameLen {
				frameData := d.buf[d.start : d.start+int(frameLen)]
				f, err := unmarshalFrame(frameData, d.maxPayload)
				if err != nil {
					return d.fail(err)
				}
				d.start += int(frameLen)
				d.consumed += int64(frameLen)
				return f, nil
			}
		}

		if err := d.fill(); err != nil {
			if errors.Is(err, io.EOF) {
				if d.end > d.start {
					return d.fail(io.ErrUnexpectedEOF)
				}
				return nil, io.EOF
			}
			return d.fail(err)
		}
	}
}

// fill reads more bytes, compacting and growing the bounded buffer as needed.
func (d *Decoder) fill() error {
	if d.start > 0 {
		copy(d.buf, d.buf[d.start:d.end])
		d.end -= d.start
		d.start = 0
	}

	if d.end >= d.maxPayload {
		return ErrTooLarge
	}

	if len(d.buf) == 0 {
		size := 4096
		if size > d.maxPayload {
			size = d.maxPayload
		}
		d.buf = make([]byte, size)
	} else if d.end == len(d.buf) {
		grown := len(d.buf) * 2
		if grown > d.maxPayload {
			grown = d.maxPayload
		}
		if grown <= len(d.buf) {
			return ErrTooLarge
		}
		larger := make([]byte, grown)
		copy(larger, d.buf[:d.end])
		d.buf = larger
	}

	n, err := d.r.Read(d.buf[d.end:])
	if n < 0 {
		return errors.New("ads: reader returned negative count")
	}
	d.end += n
	return err
}

func (d *Decoder) fail(err error) (*Frame, error) {
	d.poisoned = true
	return nil, decodeError(d.consumed, err)
}

// Encoder writes complete AMS/TCP frames to a stream. It is safe for
// concurrent use by multiple goroutines.
type Encoder struct {
	w          io.Writer
	mu         sync.Mutex
	maxPayload int
}

// NewEncoder creates a stream encoder over w.
func NewEncoder(w io.Writer, opts ...Option) *Encoder {
	cfg := buildLimit(opts)
	return &Encoder{w: w, maxPayload: cfg.maxPayload}
}

// WriteFrame encodes and writes one frame as a single write call.
func (e *Encoder) WriteFrame(f *Frame) error {
	data, err := f.marshal(e.maxPayload)
	if err != nil {
		return err
	}
	e.mu.Lock()
	defer e.mu.Unlock()
	_, err = e.w.Write(data)
	return err
}
