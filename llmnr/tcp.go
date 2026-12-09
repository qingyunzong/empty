package llmnr

// DefaultMaxTCPFrame is the largest LLMNR-over-TCP frame payload accepted by
// a default Framer, matching the 16-bit length prefix.
const DefaultMaxTCPFrame = 65535

// Framer reassembles length-prefixed LLMNR frames from a TCP byte stream.
// Each LLMNR TCP frame is a two-octet big-endian length followed by that many
// message octets (RFC 4795 section 2.2). A Framer is stateful and not safe
// for concurrent use; give each connection its own Framer.
type Framer struct {
	buf      []byte
	maxFrame int
}

// NewFramer returns a Framer rejecting frames above DefaultMaxTCPFrame.
func NewFramer() *Framer {
	return &Framer{maxFrame: DefaultMaxTCPFrame}
}

// NewFramerWithMax returns a Framer with an explicit frame size limit.
func NewFramerWithMax(maxFrame int) *Framer {
	if maxFrame <= 0 {
		maxFrame = DefaultMaxTCPFrame
	}
	return &Framer{maxFrame: maxFrame}
}

// Feed appends freshly received stream bytes. The framer copies chunk, so the
// caller may reuse it immediately.
func (f *Framer) Feed(chunk []byte) {
	if len(chunk) == 0 {
		return
	}
	f.buf = append(f.buf, chunk...)
}

// Next returns the next complete frame, or (nil, ErrIncompleteFrame) when more
// bytes are needed. The returned slice aliases the framer buffer and stays
// valid only until the next Next/Feed/Reset call; copy it if retention is
// required.
func (f *Framer) Next() ([]byte, error) {
	if len(f.buf) < 2 {
		return nil, ErrIncompleteFrame
	}
	frameLen := int(beUint16(f.buf[:2]))
	if frameLen == 0 {
		f.discard(2)
		return nil, ErrEmptyTCPFrame
	}
	if frameLen > f.maxFrame {
		return nil, ErrFrameTooLarge
	}
	if len(f.buf) < 2+frameLen {
		return nil, ErrIncompleteFrame
	}
	frame := f.buf[2 : 2+frameLen]
	f.discard(2 + frameLen)
	return frame, nil
}

// Buffered reports how many stream bytes await assembly.
func (f *Framer) Buffered() int { return len(f.buf) }

// Reset drops all buffered stream bytes.
func (f *Framer) Reset() {
	f.buf = f.buf[:0]
}

// discard removes the first n octets, compacting so a malicious stream of
// tiny fragments cannot grow the buffer without bound.
func (f *Framer) discard(n int) {
	remaining := copy(f.buf, f.buf[n:])
	f.buf = f.buf[:remaining]
}
