package ethercat

import "io"

// maxDatagramWire is one maximal datagram encoding; a stream buffer must hold
// it contiguously so zero-copy payload views never straddle a refill.
const maxDatagramWire = DatagramHeaderLen + MaxDataLen + WKCLen

// StreamDecoder decodes a continuous byte stream of concatenated EtherCAT
// frames, refilling from an io.Reader as needed. A StreamDecoder is not safe
// for concurrent use; give each goroutine its own decoder. Decoded datagrams
// alias the internal buffer and stay valid only until the next Next call;
// retain them with Datagram.Clone when needed.
type StreamDecoder struct {
	r io.Reader
	p Policy

	buf   []byte
	start int // unread window [start, end)
	end   int

	frameNo    int // 1-based index of the frame being decoded
	datagramNo int // 0-based index within the frame
	frameRem   int // payload bytes unconsumed; 0 means at a frame boundary

	atEOF bool // reader has returned io.EOF (possibly with prior data)
	err   error
}

// NewStreamDecoder wraps r with the strict default audit policy and a 4 KiB
// internal buffer.
func NewStreamDecoder(r io.Reader) *StreamDecoder {
	return NewStreamDecoderWithPolicy(r, Policy{}, 0)
}

// NewStreamDecoderWithPolicy allows a custom policy and initial buffer size.
// A zero or undersized size selects the internal default.
func NewStreamDecoderWithPolicy(r io.Reader, p Policy, bufSize int) *StreamDecoder {
	if bufSize < FrameHeaderLen+maxDatagramWire {
		bufSize = 4096
	}
	return &StreamDecoder{r: r, p: p, buf: make([]byte, bufSize)}
}

// Reset attaches a new reader and clears all decoder state while reusing the
// existing buffer and policy.
func (s *StreamDecoder) Reset(r io.Reader) {
	s.r = r
	s.start = 0
	s.end = 0
	s.frameNo = 0
	s.datagramNo = 0
	s.frameRem = 0
	s.atEOF = false
	s.err = nil
}

// FrameIndex returns the 1-based index of the frame currently being decoded.
func (s *StreamDecoder) FrameIndex() int { return s.frameNo }

// DatagramIndex returns the 0-based index of the last decoded datagram.
func (s *StreamDecoder) DatagramIndex() int { return s.datagramNo }

// Err returns the sticky terminal error; io.EOF marks a clean end of stream.
func (s *StreamDecoder) Err() error { return s.err }

// refill performs one underlying read after compacting/growing as needed.
// It returns false only on a terminal error or EOF with no new bytes.
func (s *StreamDecoder) refill() bool {
	if s.start > 0 {
		copy(s.buf, s.buf[s.start:s.end])
		s.end -= s.start
		s.start = 0
	}
	if s.end == cap(s.buf) {
		grown := make([]byte, cap(s.buf)*2)
		copy(grown, s.buf[:s.end])
		s.buf = grown
	}
	n, err := s.r.Read(s.buf[s.end:])
	if n < 0 || n > cap(s.buf)-s.end {
		s.err = io.ErrNoProgress
		return false
	}
	s.end += n
	if err != nil {
		if err == io.EOF {
			s.atEOF = true
			return n > 0
		}
		s.err = s.wrap("read", err)
		return false
	}
	if n == 0 {
		s.err = io.ErrNoProgress
		return false
	}
	return true
}

// need guarantees n contiguous unread bytes, refilling only when the current
// buffer cannot satisfy the request. It distinguishes a clean stream end
// (clean is true with io.EOF) from a mid-frame truncation.
func (s *StreamDecoder) need(n int) (ok, clean bool) {
	for s.end-s.start < n {
		if s.atEOF {
			return false, false
		}
		if !s.refill() {
			if s.err != nil {
				return false, false
			}
			// EOF reached; if nothing is buffered this is a clean boundary.
			return false, s.end-s.start == 0
		}
	}
	return true, false
}

func (s *StreamDecoder) wrap(op string, err error) *FrameError {
	return &FrameError{Frame: s.frameNo, Datagram: s.datagramNo, Op: op, Err: err}
}

func (s *StreamDecoder) fail(op string, err error) bool {
	s.err = s.wrap(op, err)
	return false
}

// Next decodes the next datagram, consuming the 2-byte frame header at frame
// boundaries. It returns false at a clean end of stream (Err returns io.EOF)
// or on the first structural or policy validation failure.
func (s *StreamDecoder) Next(d *Datagram) bool {
	if s.err != nil || d == nil {
		return false
	}

	// Frame boundary: audit the outer 11-bit length before datagram work.
	if s.frameRem == 0 {
		ok, clean := s.need(FrameHeaderLen)
		if !ok {
			if clean || s.end-s.start == 0 {
				s.err = io.EOF
			} else {
				s.fail("frame-header", ErrTruncated)
			}
			return false
		}
		hdr := uint16(s.buf[s.start]) | uint16(s.buf[s.start+1])<<8
		if hdr&0x000F != frameType {
			return s.fail("frame-header", ErrBadType)
		}
		if !s.p.AllowReservedBits && hdr&0x8000 != 0 {
			return s.fail("frame-header", ErrReservedBit)
		}
		declared := int((hdr >> 4) & 0x07FF)
		switch {
		case declared == 0:
			return s.fail("frame-header", ErrEmptyFrame)
		case declared > MaxDataLen:
			return s.fail("frame-header", ErrOversized)
		}
		s.frameNo++
		s.datagramNo = -1     // first successful Next yields index 0
		s.frameRem = declared // payload only; header consumed immediately
		s.start += FrameHeaderLen
	}

	if ok, _ := s.need(DatagramHeaderLen); !ok {
		return s.fail("header", ErrTruncated)
	}

	b := s.buf[s.start : s.start+DatagramHeaderLen]
	*d = Datagram{
		Command: Command(b[0]),
		Index:   b[1],
		Address: uint32(b[2]) | uint32(b[3])<<8 |
			uint32(b[4])<<16 | uint32(b[5])<<24,
	}
	lenWord := uint16(b[6]) | uint16(b[7])<<8
	d.More = lenWord&0x8000 != 0
	d.DataLen = lenWord & 0x07FF
	if !s.p.AllowReservedBits && lenWord&0x7800 != 0 {
		return s.fail("header", ErrReservedBit)
	}
	d.IRQ = uint16(b[8]) | uint16(b[9])<<8

	total := DatagramHeaderLen + int(d.DataLen) + WKCLen
	if total > s.frameRem {
		return s.fail("length", ErrFrameLength)
	}
	if ok, _ := s.need(total); !ok {
		return s.fail("length", ErrTruncated)
	}

	dataStart := s.start + DatagramHeaderLen
	d.Data = s.buf[dataStart : dataStart+int(d.DataLen)]
	wkcOff := dataStart + int(d.DataLen)
	d.WKC = uint16(s.buf[wkcOff]) | uint16(s.buf[wkcOff+1])<<8

	if err := checkDatagram(d, &s.p); err != nil {
		return s.fail("address", err)
	}

	s.start += total
	s.frameRem -= total

	if s.p.CheckWKC != nil {
		if err := s.p.CheckWKC(d); err != nil {
			s.fail("wkc", err)
			return false
		}
	}

	if d.More {
		if s.frameRem == 0 {
			return s.fail("m-flag", ErrMoreAtEnd)
		}
	} else if s.frameRem != 0 {
		return s.fail("m-flag", ErrChainNotClosed)
	}

	s.datagramNo++
	return true
}

// StreamEncoder writes complete EtherCAT frames to an io.Writer. It is not
// safe for concurrent use; each goroutine should own an encoder.
type StreamEncoder struct {
	w   io.Writer
	buf []byte
}

// NewStreamEncoder creates an encoder with a 4 KiB scratch buffer.
func NewStreamEncoder(w io.Writer) *StreamEncoder {
	return &StreamEncoder{w: w, buf: make([]byte, 0, 4096)}
}

// WriteFrame serializes one frame and flushes it to the underlying writer in
// a single Write call. The scratch buffer is reused across calls.
func (e *StreamEncoder) WriteFrame(datagrams []Datagram) error {
	e.buf = e.buf[:0]
	encoded, err := EncodeFrame(e.buf, datagrams)
	if err != nil {
		return err
	}
	_, err = e.w.Write(encoded)
	return err
}

// FrameBuilder incrementally accumulates datagrams and emits one frame with
// correctly chained M flags. Reuse a builder across frames to avoid
// allocation; it is not safe for concurrent use.
type FrameBuilder struct {
	dst []Datagram
}

// NewFrameBuilder returns a builder with the given datagram capacity hint.
func NewFrameBuilder(capacity int) *FrameBuilder {
	if capacity < 0 {
		capacity = 0
	}
	return &FrameBuilder{dst: make([]Datagram, 0, capacity)}
}

// Append queues one datagram. The payload is referenced, not copied.
func (b *FrameBuilder) Append(d Datagram) *FrameBuilder {
	b.dst = append(b.dst, d)
	return b
}

// Len reports the number of queued datagrams.
func (b *FrameBuilder) Len() int { return len(b.dst) }

// Reset clears queued datagrams while retaining their backing storage.
func (b *FrameBuilder) Reset() { b.dst = b.dst[:0] }

// Encode appends the complete frame to dst and resets the builder.
func (b *FrameBuilder) Encode(dst []byte) ([]byte, error) {
	out, err := EncodeFrame(dst, b.dst)
	b.Reset()
	return out, err
}
