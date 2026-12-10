package smbd

import "errors"

// errNeedMore is an internal sentinel signalling that the buffered bytes
// do not yet hold a complete frame.
var errNeedMore = errors.New("smbd: incomplete frame")

// Option configures a Decoder.
type Option func(*Decoder)

// WithMaxBuffer sets the upper bound, in bytes, of the per-connection
// reassembly buffer. Values <= 0 are rejected at construction time by
// falling back to DefaultMaxBuffer.
func WithMaxBuffer(n int) Option {
	return func(d *Decoder) {
		if n > 0 {
			d.maxBuf = n
		}
	}
}

// Decoder incrementally decodes one direction of an SMBD connection.
// It is safe to feed arbitrarily fragmented input: the same byte stream
// always yields the same frame sequence and the same rejection point,
// regardless of chunking. A Decoder is not safe for concurrent use;
// create one Decoder per connection direction.
type Decoder struct {
	role       Role
	maxBuf     int
	buf        []byte
	negotiated bool
	err        error
}

// NewDecoder returns a Decoder auditing the given connection direction.
func NewDecoder(role Role, opts ...Option) *Decoder {
	d := &Decoder{role: role, maxBuf: DefaultMaxBuffer}
	for _, opt := range opts {
		opt(d)
	}
	return d
}

// Feed appends p to the reassembly buffer and returns every frame that
// becomes complete. On a protocol violation Feed returns the frames
// decoded so far together with the rejection error, and the Decoder
// enters a permanently failed state: subsequent calls return the same
// error. Feeding a truncated (partial) frame is not an error; the bytes
// are buffered until the remainder arrives.
func (d *Decoder) Feed(p []byte) ([]Frame, error) {
	if d.err != nil {
		return nil, d.err
	}
	if len(d.buf)+len(p) > d.maxBuf {
		return nil, d.fail(ErrBufferOverflow)
	}
	d.buf = append(d.buf, p...)

	var frames []Frame
	off := 0
	for {
		f, n, err := d.parse(d.buf[off:])
		if err == errNeedMore {
			break
		}
		if err != nil {
			d.compact(off)
			return frames, d.fail(err)
		}
		frames = append(frames, f)
		off += n
	}
	d.compact(off)
	return frames, nil
}

// Close signals end of stream. It returns ErrTruncated if a partial
// frame (or no negotiation header at all) remains buffered.
func (d *Decoder) Close() error {
	if d.err != nil {
		return d.err
	}
	if len(d.buf) > 0 || !d.negotiated {
		return d.fail(ErrTruncated)
	}
	return nil
}

// Err returns the sticky error that failed the Decoder, if any.
func (d *Decoder) Err() error { return d.err }

// Buffered reports the number of undecoded bytes currently held.
func (d *Decoder) Buffered() int { return len(d.buf) }

func (d *Decoder) fail(err error) error {
	d.err = err
	return err
}

// compact drops the first off consumed bytes from the buffer while
// keeping capacity for future appends.
func (d *Decoder) compact(off int) {
	rest := len(d.buf) - off
	if rest == 0 {
		d.buf = d.buf[:0]
		return
	}
	copy(d.buf, d.buf[off:])
	d.buf = d.buf[:rest]
}

// parse attempts to decode one frame from the front of b. It returns
// errNeedMore when b holds only a partial frame.
func (d *Decoder) parse(b []byte) (Frame, int, error) {
	if !d.negotiated {
		return d.parseNegotiate(b)
	}
	if len(b) < HeaderSize {
		return nil, 0, errNeedMore
	}
	msgLen, err := dataMessageLen(b)
	if err != nil {
		return nil, 0, err
	}
	if msgLen > d.maxBuf {
		return nil, 0, ErrBufferOverflow
	}
	if len(b) < msgLen {
		return nil, 0, errNeedMore
	}
	return parseDataTransfer(b, msgLen), msgLen, nil
}

func (d *Decoder) parseNegotiate(b []byte) (Frame, int, error) {
	if d.role == RoleInitiator {
		if len(b) < HeaderSize {
			return nil, 0, errNeedMore
		}
		f, err := parseNegotiateRequest(b[:HeaderSize])
		if err != nil {
			return nil, 0, err
		}
		d.negotiated = true
		return f, HeaderSize, nil
	}
	if len(b) < negotiateResponseSize {
		return nil, 0, errNeedMore
	}
	f, err := parseNegotiateResponse(b[:negotiateResponseSize])
	if err != nil {
		return nil, 0, err
	}
	d.negotiated = true
	return f, negotiateResponseSize, nil
}
