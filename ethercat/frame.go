package ethercat

// Policy controls strictness of structural and semantic validation. The
// zero value is a strict security-audit policy: every defensive check is on.
type Policy struct {
	// AllowUnknownCommands accepts command code 0x0F and other reserved codes
	// below 0x10 instead of rejecting them. Codes above 0x0F never decode.
	AllowUnknownCommands bool
	// AllowReservedBits ignores set reserved bits in the frame header and the
	// datagram length word instead of returning ErrReservedBit.
	AllowReservedBits bool
	// AllowUnalignedDC disables the word-alignment check for reads and writes
	// targeting the distributed-clock register window 0x0900-0x09FF.
	AllowUnalignedDC bool

	// CheckWKC, when non-nil, is invoked for every decoded datagram after all
	// structural checks pass. Returning an error aborts the frame and the
	// error is wrapped with frame/datagram location. Implementations must be
	// safe for concurrent use when shared across goroutines.
	CheckWKC func(d *Datagram) error
}

// DecodeFrame parses one complete EtherCAT frame (the payload following the
// EtherType, without Ethernet FCS or padding). Returned Datagram.Data slices
// alias frame and remain valid for the lifetime of frame.
func DecodeFrame(frame []byte) ([]Datagram, error) {
	return decodeFrameInto(frame, nil, Policy{})
}

// DecodeFrameWithPolicy is DecodeFrame with an explicit audit policy.
func DecodeFrameWithPolicy(frame []byte, p Policy) ([]Datagram, error) {
	return decodeFrameInto(frame, nil, p)
}

// DecodeFrameInto reuses out for decoded datagrams, avoiding allocation on
// repeated audits. It returns the populated slice; any remaining capacity is
// untouched. The function is pure: it never writes to frame and is safe for
// concurrent use on distinct out slices.
func DecodeFrameInto(frame []byte, out []Datagram, p Policy) ([]Datagram, error) {
	return decodeFrameInto(frame, out, p)
}

func decodeFrameInto(frame []byte, out []Datagram, p Policy) ([]Datagram, error) {
	if len(frame) < FrameHeaderLen {
		if len(frame) == 0 {
			return out, ErrEmptyFrame
		}
		return out, ErrTruncated
	}
	hdr := uint16(frame[0]) | uint16(frame[1])<<8
	if hdr&0x000F != frameType {
		return out, &FrameError{Op: "frame-header", Err: ErrBadType}
	}
	if !p.AllowReservedBits && hdr&0x8000 != 0 {
		return out, &FrameError{Op: "frame-header", Err: ErrReservedBit}
	}
	declared := int((hdr >> 4) & 0x07FF)
	if declared == 0 {
		return out, &FrameError{Op: "frame-header", Err: ErrEmptyFrame}
	}
	if declared > MaxDataLen {
		return out, &FrameError{Op: "frame-header", Err: ErrOversized}
	}
	if FrameHeaderLen+declared > len(frame) {
		return out, &FrameError{Op: "frame-length", Err: ErrTruncated}
	}

	pos := FrameHeaderLen
	frameEnd := FrameHeaderLen + declared
	// Count datagrams by walking length fields (bounds-checked) so the result
	// slice is allocated at most once and the hot loop writes by index.
	count, countErr := countDatagrams(frame[FrameHeaderLen:frameEnd])
	if countErr != nil {
		return out, countErr
	}
	if cap(out) < count {
		out = make([]Datagram, 0, count)
	} else {
		out = out[:0]
	}
	idx := 0
	for pos < frameEnd {
		if frameEnd-pos < DatagramHeaderLen {
			return out, frameErr(idx, "header", ErrTruncated)
		}
		out = out[:len(out)+1]
		d := &out[len(out)-1]
		*d = Datagram{
			Command: Command(frame[pos]),
			Index:   frame[pos+1],
			Address: uint32(frame[pos+2]) | uint32(frame[pos+3])<<8 |
				uint32(frame[pos+4])<<16 | uint32(frame[pos+5])<<24,
		}
		lenWord := uint16(frame[pos+6]) | uint16(frame[pos+7])<<8
		d.More = lenWord&0x8000 != 0
		d.DataLen = lenWord & 0x07FF
		if !p.AllowReservedBits && lenWord&0x7800 != 0 {
			return out, frameErr(idx, "header", ErrReservedBit)
		}
		d.IRQ = uint16(frame[pos+8]) | uint16(frame[pos+9])<<8

		total := DatagramHeaderLen + int(d.DataLen) + WKCLen
		if total > frameEnd-pos {
			return out, frameErr(idx, "length", ErrTruncated)
		}
		d.Data = frame[pos+DatagramHeaderLen : pos+DatagramHeaderLen+int(d.DataLen)]
		wkcOff := pos + DatagramHeaderLen + int(d.DataLen)
		d.WKC = uint16(frame[wkcOff]) | uint16(frame[wkcOff+1])<<8

		if err := checkDatagram(d, &p); err != nil {
			return out, frameErr(idx, "address", err)
		}
		pos += total

		if p.CheckWKC != nil {
			if err := p.CheckWKC(d); err != nil {
				return out, frameErr(idx, "wkc", err)
			}
		}

		if d.More && pos == frameEnd {
			return out, frameErr(idx, "m-flag", ErrMoreAtEnd)
		}
		if !d.More {
			if pos != frameEnd {
				return out, frameErr(idx, "m-flag", ErrChainNotClosed)
			}
			break
		}
		idx++
	}
	if pos != frameEnd {
		return out, &FrameError{Op: "frame-length", Err: ErrFrameLength}
	}
	return out, nil
}

// StripPadding removes trailing Ethernet padding bytes given the exact frame
// length declared by the 11-bit EtherCAT header. It returns ErrTruncated for
// inputs shorter than the declared frame and never reads past the input.
func StripPadding(frame []byte) ([]byte, error) {
	if len(frame) < FrameHeaderLen {
		return nil, ErrTruncated
	}
	hdr := uint16(frame[0]) | uint16(frame[1])<<8
	declared := FrameHeaderLen + int((hdr>>4)&0x07FF)
	if declared > len(frame) {
		return nil, ErrTruncated
	}
	return frame[:declared], nil
}

// EncodeFrame serializes datagrams into one frame, writing M flags according
// to chain position and recomputing the outer 11-bit length. It appends to
// dst and returns the new slice.
func EncodeFrame(dst []byte, datagrams []Datagram) ([]byte, error) {
	if len(datagrams) == 0 {
		return dst, ErrEmptyFrame
	}
	payload := 0
	for i := range datagrams {
		if !datagrams[i].Command.Valid() {
			return dst, ErrUnknownCommand
		}
		if len(datagrams[i].Data) > MaxDataLen {
			return dst, ErrOversized
		}
		payload += DatagramHeaderLen + len(datagrams[i].Data) + WKCLen
	}
	if payload > MaxDataLen {
		// The outer header only carries an 11-bit frame length.
		return dst, ErrOversized
	}
	start := len(dst)
	need := FrameHeaderLen + payload
	if cap(dst)-start < need {
		grown := make([]byte, start, start+need)
		copy(grown, dst)
		dst = grown
	}
	dst = append(dst, 0, 0)
	for i := range datagrams {
		off := len(dst)
		dst = dst[:off+DatagramHeaderLen+len(datagrams[i].Data)+WKCLen]
		n, err := EncodeDatagram(dst[off:], &datagrams[i], i != len(datagrams)-1)
		if err != nil {
			return dst[:start], err
		}
		_ = n
	}
	hdr := (uint16(payload) << 4) | frameType
	dst[start] = byte(hdr)
	dst[start+1] = byte(hdr >> 8)
	return dst, nil
}

// EncodedFrameLen reports the exact wire length for a frame payload.
func EncodedFrameLen(datagrams []Datagram) (int, error) {
	payload := 0
	for i := range datagrams {
		n, err := EncodedDatagramLen(len(datagrams[i].Data))
		if err != nil {
			return 0, err
		}
		payload += n
		if payload > MaxDataLen {
			return 0, ErrOversized
		}
	}
	if payload == 0 {
		return 0, ErrEmptyFrame
	}
	return FrameHeaderLen + payload, nil
}

func frameErr(idx int, op string, err error) *FrameError {
	return &FrameError{Datagram: idx, Op: op, Err: err}
}

// countDatagrams walks the chain using only wire length fields and returns
// the exact number of datagrams. It performs every slice access behind an
// explicit length check so truncated input cannot panic.
func countDatagrams(payload []byte) (int, error) {
	var n int
	pos := 0
	for pos < len(payload) {
		if len(payload)-pos < DatagramHeaderLen {
			return n, frameErr(n, "header", ErrTruncated)
		}
		lenWord := uint16(payload[pos+6]) | uint16(payload[pos+7])<<8
		dataLen := int(lenWord & 0x07FF)
		total := DatagramHeaderLen + dataLen + WKCLen
		if total > len(payload)-pos {
			return n, frameErr(n, "length", ErrTruncated)
		}
		pos += total
		n++
		if lenWord&0x8000 == 0 {
			break
		}
	}
	return n, nil
}
