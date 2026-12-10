package quicwire

// cursor is a bounds-checked view over a frame packet buffer. Every accessor
// returns an error instead of slicing out of range, so malformed input can
// never panic.
type cursor struct {
	b   []byte
	pos int
}

func (c *cursor) remaining() int { return len(c.b) - c.pos }

func (c *cursor) byte() (byte, error) {
	if c.pos >= len(c.b) {
		return 0, ErrIncomplete
	}
	v := c.b[c.pos]
	c.pos++
	return v, nil
}

func (c *cursor) varint() (uint64, error) {
	v, n, err := ReadVarIntCanonical(c.b[c.pos:])
	if err != nil {
		return 0, err
	}
	c.pos += n
	return v, nil
}

// takeBytes returns a slice of length n referencing the input buffer (no
// copy), advancing the cursor.
func (c *cursor) takeBytes(n int) ([]byte, error) {
	if n < 0 || c.pos > len(c.b)-n {
		return nil, ErrIncomplete
	}
	if n == 0 {
		c.pos += 0
		return nil, nil
	}
	out := c.b[c.pos : c.pos+n]
	c.pos += n
	return out, nil
}

func (c *cursor) fixedBytes(n int) ([]byte, error) { return c.takeBytes(n) }

// ParseFrame decodes one frame from the front of packet. It returns the frame,
// the number of wire bytes consumed and an error if the input is truncated or
// carries an illegal/unknown frame type. Data fields reference packet directly
// without copying; do not mutate packet while using the returned frame.
//
// A STREAM frame without a Length field (0x0a/0x0c/0x0e style) is defined to
// consume the rest of packet.
func ParseFrame(packet []byte) (Frame, int, error) {
	return parseFrame(packet, true)
}

// parseFrame is shared by packet parsing and StreamReader. In packet mode a
// missing byte is a hard failure; in stream mode (packetMode=false) the same
// condition returns ErrIncomplete so the caller can refill its buffer.
func parseFrame(b []byte, packetMode bool) (Frame, int, error) {
	c := cursor{b: b}
	typ, err := c.byte()
	if err != nil {
		return nil, 0, err
	}

	var f Frame
	switch {
	case typ == TypePadding:
		f = PaddingFrame{}
	case typ == TypePing:
		f = PingFrame{}
	case typ == TypeHandshakeDone:
		f = HandshakeDoneFrame{}
	case typ == TypeResetStream:
		f, err = parseResetStream(&c)
	case typ == TypeStopSending:
		f, err = parseStopSending(&c)
	case typ == TypeAck || typ == TypeAckECN:
		f, err = parseAck(&c, typ)
	case typ == TypeCrypto:
		f, err = parseCrypto(&c)
	case typ == TypeNewToken:
		f, err = parseNewToken(&c)
	case typ >= TypeStream && typ <= 0x0f:
		f, err = parseStream(&c, typ, packetMode)
	case typ == TypeMaxData:
		var v uint64
		v, err = c.varint()
		f = &MaxDataFrame{MaximumData: v}
	case typ == TypeMaxStreamData:
		f, err = parseMaxStreamData(&c)
	case typ == TypeMaxStreamsBidi || typ == TypeMaxStreamsUni:
		var v uint64
		v, err = c.varint()
		if err == nil && v > TypeMaxStreamsLimit {
			err = ErrInvalidFrame
		}
		f = &MaxStreamsFrame{MaximumStreams: v, Bidi: typ == TypeMaxStreamsBidi}
	case typ == TypeDataBlocked:
		var v uint64
		v, err = c.varint()
		f = &DataBlockedFrame{MaximumData: v}
	case typ == TypeStreamDataBlocked:
		f, err = parseStreamDataBlocked(&c)
	case typ == TypeStreamsBlockedBidi || typ == TypeStreamsBlockedUni:
		var v uint64
		v, err = c.varint()
		if err == nil && v > TypeMaxStreamsLimit {
			err = ErrInvalidFrame
		}
		f = &StreamsBlockedFrame{MaximumStreams: v, Bidi: typ == TypeStreamsBlockedBidi}
	case typ == TypeNewConnectionID:
		f, err = parseNewConnectionID(&c)
	case typ == TypeRetireConnectionID:
		var v uint64
		v, err = c.varint()
		f = &RetireConnectionIDFrame{Sequence: v}
	case typ == TypePathChallenge:
		f, err = parsePathChallenge(&c)
	case typ == TypePathResponse:
		f, err = parsePathResponse(&c)
	case typ == TypeConnectionClose || typ == TypeApplicationClose:
		f, err = parseConnectionClose(&c, typ)
	default:
		// 0x1f is reserved; any byte not matched above is illegal.
		return nil, 0, ErrUnknownFrameType
	}
	if err != nil {
		return nil, 0, err
	}
	return f, c.pos, nil
}
