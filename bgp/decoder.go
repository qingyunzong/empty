package bgp

import (
	"bytes"
	"encoding/binary"
	"fmt"
)

// Decoder incrementally decodes BGP messages from a byte stream.
// It is safe to feed arbitrarily fragmented data; the sequence of
// produced messages and the rejection point depend only on the byte
// stream, never on chunk boundaries. A Decoder is not safe for
// concurrent use; use one Decoder per session.
//
// Once Feed reports an error the decoder is permanently failed and
// every subsequent Feed returns the same error, so a corrupt peer can
// never poison the local routing view with partially parsed state.
type Decoder struct {
	buf    []byte
	maxMsg int
	maxBuf int
	err    error
}

// Option configures a Decoder.
type Option func(*Decoder)

// WithMaxMessageSize sets the largest accepted message, including the
// 19-byte header. Values are clamped to [HeaderLen, 65535].
func WithMaxMessageSize(n int) Option {
	return func(d *Decoder) {
		if n < HeaderLen {
			n = HeaderLen
		}
		if n > 0xffff {
			n = 0xffff
		}
		d.maxMsg = n
	}
}

// WithMaxBufferSize sets the per-session buffering ceiling. If
// unconsumed buffered bytes exceed it, Feed fails with
// ErrBufferOverflow. It should be at least the maximum message size;
// a smaller ceiling makes large messages undeliverable.
func WithMaxBufferSize(n int) Option {
	return func(d *Decoder) { d.maxBuf = n }
}

// NewDecoder returns a Decoder with the given options. By default the
// message size limit is MaxMessageLen (4096) and the buffer ceiling is
// DefaultMaxBuffer (4 MiB).
func NewDecoder(opts ...Option) *Decoder {
	d := &Decoder{maxMsg: MaxMessageLen, maxBuf: DefaultMaxBuffer}
	for _, o := range opts {
		o(d)
	}
	return d
}

// Buffered reports how many undecoded bytes are currently held.
func (d *Decoder) Buffered() int { return len(d.buf) }

// Err returns the sticky session error, if any.
func (d *Decoder) Err() error { return d.err }

func (d *Decoder) fail(err error) error {
	d.err = err
	return err
}

// Feed consumes p and returns every message completed by it. Messages
// parsed before a stream error are returned together with that error.
func (d *Decoder) Feed(p []byte) ([]Message, error) {
	if d.err != nil {
		return nil, d.err
	}
	d.buf = append(d.buf, p...)
	var msgs []Message
	for len(d.buf) >= HeaderLen {
		if !bytes.Equal(d.buf[:16], marker[:]) {
			return msgs, d.fail(fmt.Errorf("%w: got %x", ErrMarker, d.buf[:4]))
		}
		ln := int(binary.BigEndian.Uint16(d.buf[16:18]))
		if ln < MinMessageLen || ln > d.maxMsg {
			return msgs, d.fail(fmt.Errorf("%w: header declares %d bytes", ErrLength, ln))
		}
		if len(d.buf) < ln {
			break // incomplete message; wait for more data
		}
		m, err := unmarshal(Type(d.buf[18]), d.buf[HeaderLen:ln])
		if err != nil {
			return msgs, d.fail(err)
		}
		msgs = append(msgs, m)
		d.buf = d.buf[ln:]
	}
	if len(d.buf) > d.maxBuf {
		return msgs, d.fail(fmt.Errorf("%w: %d bytes buffered (limit %d)",
			ErrBufferOverflow, len(d.buf), d.maxBuf))
	}
	if len(d.buf) == 0 && cap(d.buf) > d.maxBuf {
		d.buf = nil // release an oversized backing array
	}
	return msgs, nil
}

// Decode parses exactly one message from a complete wire encoding.
// It returns an error if trailing or missing bytes remain.
func Decode(data []byte) (Message, error) {
	if len(data) < HeaderLen {
		return nil, fmt.Errorf("%w: header needs %d bytes, have %d", ErrTruncated, HeaderLen, len(data))
	}
	if !bytes.Equal(data[:16], marker[:]) {
		return nil, ErrMarker
	}
	ln := int(binary.BigEndian.Uint16(data[16:18]))
	if ln != len(data) {
		return nil, fmt.Errorf("%w: header declares %d bytes, have %d", ErrLength, ln, len(data))
	}
	if ln < MinMessageLen || ln > MaxMessageLen {
		return nil, fmt.Errorf("%w: %d bytes", ErrLength, ln)
	}
	return unmarshal(Type(data[18]), data[HeaderLen:])
}
