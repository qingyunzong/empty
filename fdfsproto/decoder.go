package fdfsproto

import "fmt"

// FrameHandler receives one complete frame. The body slice aliases the
// decoder's internal buffer or the caller's Feed slice; it is valid only
// during the call. Copy it if it must outlive the callback. Returning a
// non-nil error aborts Feed and is propagated to the caller.
type FrameHandler func(h Header, body []byte) error

// Decoder is a streaming FastDFS frame decoder. Feed it arbitrary byte
// fragments; the frames delivered to the handler depend only on the byte
// stream, never on the fragmentation.
//
// A Decoder never buffers more than HeaderSize+MaxPkgLen bytes: pkg_len is
// validated the moment the 10-byte header completes, before any allocation
// proportional to it, and the reassembly buffer is sized exactly to the
// declared frame. A Decoder is not safe for concurrent use; use one per
// connection.
type Decoder struct {
	handler FrameHandler
	minBody func(cmd byte) int64

	buf  []byte // reassembly buffer, only used for partial frames
	hdr  Header // header of the frame currently being reassembled
	need int    // total frame bytes expected once the header is known; 0 = header incomplete
}

// Option customizes a Decoder.
type Option func(*Decoder)

// WithMinBodyLen replaces the fixed-header minimum body length table
// (MinBodyLen by default). The function must return the smallest legal
// pkg_len for cmd, or 0 to accept any size.
func WithMinBodyLen(fn func(cmd byte) int64) Option {
	return func(d *Decoder) { d.minBody = fn }
}

// NewDecoder returns a Decoder dispatching complete frames to handler.
func NewDecoder(handler FrameHandler, opts ...Option) *Decoder {
	d := &Decoder{handler: handler, minBody: MinBodyLen}
	for _, opt := range opts {
		opt(d)
	}
	return d
}

// Reset drops all partially reassembled state, e.g. after a transport
// error. The handler and options are kept.
func (d *Decoder) Reset() {
	if cap(d.buf) > 1<<20 {
		// Do not pin a multi-megabyte reassembly buffer on an idle
		// connection after a large frame.
		d.buf = nil
	} else {
		d.buf = d.buf[:0]
	}
	d.hdr = Header{}
	d.need = 0
}

// Buffered returns the number of bytes currently held for an incomplete
// frame. It never exceeds HeaderSize+MaxPkgLen.
func (d *Decoder) Buffered() int { return len(d.buf) }

// checkHeader validates a complete header sitting at the start of b.
func (d *Decoder) checkHeader(b []byte) (Header, error) {
	h, err := ParseHeader(b)
	if err != nil {
		return Header{}, err
	}
	if min := d.minBody(h.Cmd); h.PkgLen < min {
		return Header{}, fmt.Errorf("%w: cmd=%d pkg_len=%d min=%d", ErrBodyTooShort, h.Cmd, h.PkgLen, min)
	}
	return h, nil
}

// Feed consumes the next fragment of the byte stream. Fragments may be of
// any size and split at any byte boundary, including inside the header.
// The first error encountered (protocol violation or handler error) is
// returned; the decoder is then left in an unspecified state and Reset
// should be called before reuse.
func (d *Decoder) Feed(p []byte) error {
	for len(p) > 0 {
		if len(d.buf) == 0 {
			// Fast path: no partial frame pending, parse straight out of
			// the caller's slice with zero copies.
			if len(p) < HeaderSize {
				d.buf = append(d.buf, p...)
				return nil
			}
			h, err := d.checkHeader(p)
			if err != nil {
				return err
			}
			frameLen := HeaderSize + int(h.PkgLen)
			if len(p) >= frameLen {
				if err := d.handler(h, p[HeaderSize:frameLen]); err != nil {
					return err
				}
				p = p[frameLen:]
				continue
			}
			// Partial frame: size the reassembly buffer exactly to the
			// declared frame so capacity can never exceed the 16 MiB cap.
			d.hdr = h
			d.need = frameLen
			if cap(d.buf) >= frameLen {
				d.buf = append(d.buf[:0], p...)
			} else {
				d.buf = make([]byte, len(p), frameLen)
				copy(d.buf, p)
			}
			return nil
		}

		// Slow path: complete the buffered unit (header, then frame).
		want := d.need
		if want == 0 {
			want = HeaderSize
		}
		take := want - len(d.buf)
		if take > len(p) {
			take = len(p)
		}
		d.buf = append(d.buf, p[:take]...)
		p = p[take:]
		if len(d.buf) < want {
			return nil
		}

		if d.need == 0 {
			// Header just completed; validate before allocating the body.
			h, err := d.checkHeader(d.buf)
			if err != nil {
				return err
			}
			d.hdr = h
			d.need = HeaderSize + int(h.PkgLen)
			if h.PkgLen == 0 {
				d.Reset()
				if err := d.handler(h, nil); err != nil {
					return err
				}
				continue
			}
			// Grow the reassembly buffer to exactly the declared frame
			// size; d.need <= HeaderSize+MaxPkgLen bounds the allocation.
			if cap(d.buf) < d.need {
				nb := make([]byte, HeaderSize, d.need)
				copy(nb, d.buf)
				d.buf = nb
			}
			continue
		}

		// Frame complete.
		h := d.hdr
		body := d.buf[HeaderSize:d.need]
		d.Reset()
		if err := d.handler(h, body); err != nil {
			return err
		}
	}
	return nil
}
