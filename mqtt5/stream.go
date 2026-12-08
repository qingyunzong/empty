package mqtt5

import "io"

// DefaultMaxPacketSize is the cap applied when StreamDecoderConfig is left
// at its zero value: 256 MiB, the largest frame a 4-byte remaining length
// can describe.
const DefaultMaxPacketSize = 1 << 28

// StreamDecoder incrementally reassembles MQTT 5.0 packets from arbitrary
// TCP segment boundaries. It is safe only for serial use by a single
// goroutine; a broker connection owns one decoder per connection.
type StreamDecoder struct {
	buf       []byte
	start     int
	maxPacket uint32
}

// NewStreamDecoder builds a decoder with the default packet size limit.
func NewStreamDecoder() *StreamDecoder {
	return &StreamDecoder{maxPacket: DefaultMaxPacketSize}
}

// NewStreamDecoderWithLimit builds a decoder that rejects frames whose
// remaining length exceeds maxPacketSize with CodePacketTooLarge.
func NewStreamDecoderWithLimit(maxPacketSize uint32) *StreamDecoder {
	if maxPacketSize == 0 {
		maxPacketSize = DefaultMaxPacketSize
	}
	return &StreamDecoder{maxPacket: maxPacketSize}
}

// Feed appends a segment of the TCP byte stream. It never retains src: the
// bytes are copied into an internal buffer, so callers may reuse src after
// Feed returns.
func (d *StreamDecoder) Feed(src []byte) error {
	if len(src) == 0 {
		return nil
	}
	d.compact()
	d.buf = append(d.buf, src...)
	// Only enforce the packet-size limit here, and only after the packet
	// type and remaining length are both readable. All other validation is
	// deferred to Next -> Decode so streamed and one-shot decoding return
	// byte-identical error codes for identical input.
	view := d.buf[d.start:]
	if len(view) < 2 {
		return nil
	}
	pType := PacketType(view[0] >> 4)
	if pType < TypeConnect || pType > TypeAuth {
		return nil // reported precisely by Decode
	}
	rem, _, err := decodeVBI(view[1:])
	if err != nil {
		if ErrorCode(err) == CodeTruncated {
			return nil
		}
		return nil // reported precisely by Decode
	}
	if rem > d.maxPacket {
		return ErrPacketTooLarge
	}
	return nil
}

// Write implements io.Writer and is equivalent to Feed.
func (d *StreamDecoder) Write(src []byte) (int, error) {
	if err := d.Feed(src); err != nil {
		return 0, err
	}
	return len(src), nil
}

// Next decodes one complete packet from the buffered stream. It returns
// ErrTruncated when more bytes are needed; any other error is a hard
// protocol violation and the stream must be considered unsynchronizable.
func (d *StreamDecoder) Next() (*Packet, error) {
	p, n, err := d.Peek()
	if err != nil {
		return nil, err
	}
	d.start += n
	return p, nil
}

// Peek decodes the next packet without consuming it. The returned packet
// aliases the decoder's internal buffer; it stays valid until the packet is
// consumed with Next or the decoder is reset. Feed never moves bytes of an
// unconsumed packet, while Next compacts the remaining tail only after the
// current packet has been logically consumed.
func (d *StreamDecoder) Peek() (*Packet, int, error) {
	if d.start >= len(d.buf) {
		return nil, 0, ErrTruncated
	}
	p, n, err := Decode(d.buf[d.start:])
	if err != nil {
		if ErrorCode(err) == CodeTruncated {
			return nil, 0, ErrTruncated
		}
		return nil, 0, err
	}
	return p, n, nil
}

// Buffered reports how many undecoded bytes are currently held.
func (d *StreamDecoder) Buffered() int { return len(d.buf) - d.start }

// Reset drops all buffered state.
func (d *StreamDecoder) Reset() {
	d.buf = d.buf[:0]
	d.start = 0
}

// compact detaches the undecoded tail into a fresh backing array. A fresh
// array is required (rather than an in-place move) because packets already
// returned to the caller may alias the old array through zero-copy payload
// and binary fields; moving bytes underneath them would corrupt their data.
// When the whole buffer has been consumed, the old array is dropped so its
// memory can be reclaimed.
func (d *StreamDecoder) compact() {
	if d.start == 0 {
		return
	}
	if d.start >= len(d.buf) {
		d.buf = nil
		d.start = 0
		return
	}
	tail := make([]byte, len(d.buf)-d.start)
	copy(tail, d.buf[d.start:])
	d.buf = tail
	d.start = 0
}

// PacketReader adapts an io.Reader (e.g. a net.Conn) to packet-at-a-time
// reads using an internal StreamDecoder.
type PacketReader struct {
	r   io.Reader
	dec *StreamDecoder
	tmp [4096]byte
}

// NewPacketReader wraps r with the default decoder configuration.
func NewPacketReader(r io.Reader) *PacketReader {
	return &PacketReader{r: r, dec: NewStreamDecoder()}
}

// NewPacketReaderWithLimit wraps r with an explicit packet size limit.
func NewPacketReaderWithLimit(r io.Reader, maxPacketSize uint32) *PacketReader {
	return &PacketReader{r: r, dec: NewStreamDecoderWithLimit(maxPacketSize)}
}

// ReadPacket returns the next fully reassembled packet, blocking on the
// underlying reader only when the current buffer is incomplete.
func (pr *PacketReader) ReadPacket() (*Packet, error) {
	for {
		p, err := pr.dec.Next()
		if err == nil {
			return p, nil
		}
		if ErrorCode(err) != CodeTruncated {
			return nil, err
		}
		n, rerr := pr.r.Read(pr.tmp[:])
		if n > 0 {
			if ferr := pr.dec.Feed(pr.tmp[:n]); ferr != nil {
				return nil, ferr
			}
		}
		if rerr != nil {
			return nil, rerr
		}
	}
}
