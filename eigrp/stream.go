package eigrp

import "io"

// Decoder reassembles EIGRP frames from an arbitrarily fragmented byte
// stream. Its working memory never exceeds the configured MaxMemory
// ceiling regardless of input chunk sizes or truncation patterns.
//
// A Decoder is not safe for concurrent use by itself; deploy one decoder
// per goroutine (or per autonomous system) for parallel workloads.
type Decoder struct {
	maxMemory int
	buf       []byte
	// streamPos is the absolute stream offset of buf[0].
	streamPos int64
	// broken holds the first fatal rejection; once set, every Next call
	// returns it until Reset is invoked.
	broken error
	// closed marks an explicit stream end so a partial final frame can be
	// rejected as truncation instead of awaiting more Writes.
	closed bool
}

// NewDecoder constructs a Decoder with the DefaultMaxMemory ceiling.
func NewDecoder() *Decoder {
	return NewDecoderWithMemory(DefaultMaxMemory)
}

// NewDecoderWithMemory constructs a Decoder whose buffered working memory
// never exceeds maxMemory bytes. Non-positive values are clamped to the
// 20-byte header minimum so progress remains possible.
func NewDecoderWithMemory(maxMemory int) *Decoder {
	if maxMemory < HeaderLen {
		maxMemory = HeaderLen
	}
	return &Decoder{maxMemory: maxMemory}
}

// MaxMemory returns the configured working-memory ceiling.
func (d *Decoder) MaxMemory() int { return d.maxMemory }

// Buffered returns the number of undecoded bytes currently held.
func (d *Decoder) Buffered() int { return len(d.buf) }

// Reset discards all buffered state and sticky errors, reusing the
// existing backing capacity where possible.
func (d *Decoder) Reset() {
	d.buf = d.buf[:0]
	d.streamPos = 0
	d.broken = nil
	d.closed = false
}

// Close signals that no further stream bytes will arrive. Any buffered
// partial frame is then reported as a truncation error by Next.
func (d *Decoder) Close() error {
	d.closed = true
	return nil
}

// Write appends stream bytes. It never retains the caller's slice.
// ErrMemoryLimit (wrapped as a fatal RejectError) is returned if the
// append would exceed the memory ceiling; the decoder is then broken.
func (d *Decoder) Write(p []byte) (int, error) {
	if d.broken != nil {
		return 0, d.broken
	}
	if d.closed {
		d.fail(io.ErrClosedPipe)
		return 0, d.broken
	}
	if len(p) > d.maxMemory-len(d.buf) {
		d.fail(ErrMemoryLimit)
		return 0, d.broken
	}
	d.buf = append(d.buf, p...)
	return len(p), nil
}

// Next decodes the next complete frame. It returns:
//   - (packet, nil) when a full frame was available,
//   - (nil, ErrNeedMore) when the buffer holds only part of a frame,
//   - (nil, io.EOF) when the buffer is empty at a clean stream end,
//   - (nil, *RejectError) on a fatal validation failure.
//
// Rejection offsets are measured from the start of the whole byte stream
// and are identical for whole-packet, randomly fragmented and byte-wise
// feeding patterns.
func (d *Decoder) Next() (*Packet, error) {
	if d.broken != nil {
		return nil, d.broken
	}
	if len(d.buf) == 0 {
		return nil, io.EOF
	}

	frameLen, pkt, perr := d.nextFrame()
	if perr != nil {
		d.fail(perr)
		return nil, d.broken
	}
	if frameLen < 0 {
		// Incomplete frame: wait for more bytes unless the stream ended.
		if d.closed {
			d.fail(ErrTruncated)
			return nil, d.broken
		}
		return nil, ErrNeedMore
	}

	// Advance the reassembly window. The re-slice keeps the existing
	// backing array without allocating, so peak memory stays bounded.
	d.buf = d.buf[frameLen:]
	d.streamPos += int64(frameLen)
	return pkt, nil
}

// nextFrame walks TLV-chain candidate boundaries and returns the first
// prefix that fully validates. It returns frameLen == -1 while the frame
// is still arriving.
//
// Framing rule: a frame is one length-delimited TLV chain. At each chain
// boundary, if the prefix from the frame header validates (checksum and
// structure) it is a committed frame; otherwise the chain is extended.
// When a chain ends exactly at the buffer end the boundary is definite
// and the parse result is final even on failure. All decisions depend
// solely on the buffered bytes, so every fragmentation pattern reaches
// the same outcome at the same absolute stream offset.
func (d *Decoder) nextFrame() (int, *Packet, error) {
	buf := d.buf
	if len(buf) < HeaderLen {
		return -1, nil, nil
	}
	off := HeaderLen
	region := len(buf)
	for off < region {
		if region-off < 4 {
			return -1, nil, nil
		}
		tlvLen := int(u16(buf[off+2 : off+4]))
		if tlvLen < 4 {
			return 0, nil, ErrTLVTooShort
		}
		end := off + tlvLen
		if end > d.maxMemory {
			return 0, nil, ErrTLVOverflow
		}
		if end > region {
			return -1, nil, nil
		}
		off = end

		// A following valid EIGRP header at the chain boundary marks the
		// start of the next frame deterministically, so the current chain
		// is the complete frame even when its checksum is wrong.
		if off < region && region-off >= HeaderLen && looksLikeHeader(buf[off:]) {
			pkt, err := parseFrame(buf[:off])
			if err != nil {
				return 0, nil, err
			}
			return off, pkt, nil
		}

		pkt, err := parseFrame(buf[:off])
		switch {
		case err == nil && off == region:
			// Valid frame ending exactly at the buffered bytes.
			return off, pkt, nil
		case err == nil:
			// Valid frame boundary with more bytes buffered behind it.
			return off, pkt, nil
		case off == region:
			// Chain consumes the whole buffer: a definite frame boundary
			// that fails validation, so reject now rather than waiting.
			return 0, nil, err
		default:
			// Prefix does not validate and more TLV bytes exist; keep
			// extending the chain toward the real frame boundary.
		}
	}
	// Header-only buffer is always an incomplete frame.
	return -1, nil, nil
}

// looksLikeHeader recognizes the start of a new EIGRP frame: the only
// legal version byte followed by an assigned opcode. It is applied only
// at TLV-chain boundaries as a structural delimiter.
func looksLikeHeader(b []byte) bool {
	return b[0] == ProtocolVersion && ValidOpcode(b[1])
}

// DecodeAll drains any complete frames currently buffered. The returned
// slice only contains successfully decoded packets; the first non-EOF
// error terminates draining and is returned to the caller.
func (d *Decoder) DecodeAll() ([]*Packet, error) {
	var out []*Packet
	for {
		pkt, err := d.Next()
		if err != nil {
			if err == ErrNeedMore || err == io.EOF {
				return out, nil
			}
			return out, err
		}
		out = append(out, pkt)
	}
}

// fail records a sticky rejection annotated with the current frame's
// absolute stream offset.
func (d *Decoder) fail(err error) {
	if d.broken == nil {
		d.broken = &RejectError{Offset: d.streamPos, Err: err}
	}
}
