package mcodec

import "encoding/binary"

const binaryHeaderLen = 24

// Decoder incrementally reconstructs Memcached binary and Meta Text frames
// from arbitrarily fragmented byte streams.
//
// A Decoder is not safe for concurrent use. Hand one Decoder per connection,
// or share Decoders through a sync.Pool with Reset between connections.
type Decoder struct {
	cfg     Config
	maxSize int
	proto   Protocol

	buf   []byte
	off   int
	fatal bool
	err   error

	frame   Frame
	bin     BinaryFrame
	meta    MetaFrame
	ranges  [16][2]int
	nRanges int
}

// NewDecoder creates a Decoder with the given configuration.
func NewDecoder(cfg Config) *Decoder {
	if cfg.MaxFrameSize <= 0 {
		cfg.MaxFrameSize = DefaultMaxFrameSize
	}
	d := &Decoder{cfg: cfg, maxSize: cfg.MaxFrameSize}
	d.frame.Binary = &d.bin
	d.frame.Meta = &d.meta
	return d
}

// Protocol returns the detected wire protocol, or ProtocolUnknown before the
// first byte has been inspected.
func (d *Decoder) Protocol() Protocol { return d.proto }

// Buffered returns the number of bytes retained for an in-flight frame.
func (d *Decoder) Buffered() int { return len(d.buf) - d.off }

// MaxFrameSize returns the configured single-frame byte limit.
func (d *Decoder) MaxFrameSize() int { return d.maxSize }

// Reset returns the decoder to its initial state, retaining backing capacity.
func (d *Decoder) Reset() {
	d.buf = d.buf[:0]
	d.off = 0
	d.fatal = false
	d.err = nil
	d.proto = ProtocolUnknown
	d.frame.Reset()
}

// Feed appends a TCP segment to the decoder. The slice is copied and may be
// reused by the caller immediately. Feed rejects segments whose accumulation
// would exceed the frame size limit before growing the buffer.
func (d *Decoder) Feed(p []byte) (int, error) {
	if d.fatal {
		return 0, d.err
	}
	pending := len(d.buf) - d.off
	if d.maxSize > 0 && pending+len(p) > d.maxSize {
		d.fail(ErrFrameTooLarge)
		return 0, d.err
	}
	if d.off > 0 {
		n := copy(d.buf, d.buf[d.off:])
		d.buf = d.buf[:n]
		d.off = 0
	}
	d.buf = append(d.buf, p...)
	return len(p), nil
}

// Finish reports whether every buffered byte formed a complete frame.
func (d *Decoder) Finish() error {
	if d.fatal {
		return d.err
	}
	if d.Buffered() != 0 {
		return ErrTruncated
	}
	return nil
}

// Next decodes the next complete frame, returning ErrNeedMoreData when the
// buffered bytes do not yet contain one. The returned frame references the
// decoder buffer and is invalidated by the next Feed or Next call.
func (d *Decoder) Next() (*Frame, error) {
	if d.fatal {
		return nil, d.err
	}
	if err := d.detect(); err != nil {
		return nil, err
	}
	d.frame.Reset()
	switch d.proto {
	case ProtocolBinary:
		return d.nextBinary()
	case ProtocolMeta:
		return d.nextMeta()
	default:
		return nil, ErrNeedMoreData
	}
}

func (d *Decoder) fail(err error) {
	d.fatal = true
	d.err = err
}

func (d *Decoder) detect() error {
	if d.proto != ProtocolUnknown {
		return nil
	}
	if len(d.buf) == d.off {
		return ErrNeedMoreData
	}
	c := d.buf[d.off]
	switch d.cfg.Protocol {
	case ProtocolBinary:
		if c != 0x80 && c != 0x81 {
			d.fail(ErrBadMagic)
			return d.err
		}
		d.proto = ProtocolBinary
	case ProtocolMeta:
		if c == 0x80 || c == 0x81 || c < 0x20 || c > 0x7e {
			d.fail(ErrIllegalByte)
			return d.err
		}
		d.proto = ProtocolMeta
	default:
		switch {
		case c == 0x80 || c == 0x81:
			d.proto = ProtocolBinary
		case c >= 0x80:
			d.fail(ErrBadMagic)
			return d.err
		case c >= 0x20 && c <= 0x7e:
			d.proto = ProtocolMeta
		default:
			d.fail(ErrIllegalByte)
			return d.err
		}
	}
	return nil
}

func (d *Decoder) nextBinary() (*Frame, error) {
	buf := d.buf[d.off:]
	if len(buf) < binaryHeaderLen {
		return nil, ErrNeedMoreData
	}
	magic := buf[0]
	if magic != 0x80 && magic != 0x81 {
		d.fail(ErrBadMagic)
		return nil, d.err
	}
	keyLength := int(binary.BigEndian.Uint16(buf[2:4]))
	extrasLength := int(buf[4])
	bodyLength := int(binary.BigEndian.Uint32(buf[8:12]))
	total := binaryHeaderLen + bodyLength
	if d.maxSize > 0 && total > d.maxSize {
		d.fail(ErrFrameTooLarge)
		return nil, d.err
	}
	if len(buf) < total {
		return nil, ErrNeedMoreData
	}
	if extrasLength+keyLength > bodyLength {
		d.fail(ErrBinaryBodyUnderflow)
		return nil, d.err
	}

	kind := KindRequest
	if magic == 0x81 {
		kind = KindResponse
	}
	b := &d.bin
	b.Kind = kind
	b.Magic = magic
	b.Opcode = buf[1]
	b.KeyLength = uint16(keyLength)
	b.ExtrasLength = uint8(extrasLength)
	b.DataType = buf[5]
	statusOrVBucket := binary.BigEndian.Uint16(buf[6:8])
	if kind == KindResponse {
		b.Status = statusOrVBucket
	} else {
		b.VBucketID = statusOrVBucket
	}
	b.Opaque = binary.BigEndian.Uint32(buf[12:16])
	b.CAS = binary.BigEndian.Uint64(buf[16:24])

	body := buf[binaryHeaderLen:total]
	b.Extras = body[:extrasLength]
	b.Key = body[extrasLength : extrasLength+keyLength]
	b.Value = body[extrasLength+keyLength : bodyLength]
	b.Raw = buf[:total]

	d.off += total
	d.frame.Protocol = ProtocolBinary
	return &d.frame, nil
}

func (d *Decoder) nextMeta() (*Frame, error) {
	buf := d.buf[d.off:]
	nl := indexNewline(buf)
	if nl < 0 {
		if d.maxSize > 0 && len(buf) >= d.maxSize {
			d.fail(ErrFrameTooLarge)
			return nil, d.err
		}
		return nil, ErrNeedMoreData
	}
	if nl == 0 || buf[nl-1] != '\r' {
		d.fail(ErrIllegalWhitespace)
		return nil, d.err
	}
	line := buf[:nl-1]

	command, tokenRanges, err := d.splitMetaLine(line)
	if err != nil {
		d.fail(err)
		return nil, d.err
	}
	isRequest, isResponse := classifyCommand(command)
	if !isRequest && !isResponse {
		d.fail(ErrUnknownCommand)
		return nil, d.err
	}
	kind := KindRequest
	if isResponse {
		kind = KindResponse
	}

	m := &d.meta
	m.Flags = m.Flags[:0]
	m.Args = m.Args[:0]
	m.Kind = kind
	m.Command = command

	if bEquals(command, "EN") {
		// EN carries free-form human-readable text rather than flags.
		if len(line) > 3 {
			if line[2] != ' ' {
				d.fail(ErrIllegalWhitespace)
				return nil, d.err
			}
			m.Message = line[3:]
		}
		return d.finishMetaFrame(buf, nl+1)
	}

	var positional [][2]int
	if isRequest {
		if len(tokenRanges) < 2 {
			d.fail(ErrInvalidMetaArgument)
			return nil, d.err
		}
		m.Key = line[tokenRanges[1][0]:tokenRanges[1][1]]
		positional = tokenRanges[2:]
		if bEquals(command, "ms") && len(positional) > 0 {
			// "ms" carries a numeric datlen positional before its flags.
			first := line[positional[0][0]:positional[0][1]]
			if isAllDigits(first) {
				m.Args = append(m.Args, first)
				positional = positional[1:]
			}
		}
	} else if bEquals(command, "VA") {
		if len(tokenRanges) < 2 {
			d.fail(ErrInvalidMetaArgument)
			return nil, d.err
		}
		first := line[tokenRanges[1][0]:tokenRanges[1][1]]
		if !isAllDigits(first) {
			d.fail(ErrInvalidMetaArgument)
			return nil, d.err
		}
		m.Args = append(m.Args, first)
		positional = tokenRanges[2:]
	} else {
		// Bare responses (HD/NS/EX/MF/MN/ME) put flags right after verb.
		positional = tokenRanges[1:]
	}

	if err := d.parseMetaFlags(line, positional, kind, m); err != nil {
		d.fail(err)
		return nil, d.err
	}

	frameLen := nl + 1
	if bEquals(command, "ms") || bEquals(command, "VA") {
		if len(m.Args) == 0 {
			d.fail(ErrInvalidMetaArgument)
			return nil, d.err
		}
		datlen, err := parseUintBytes(m.Args[0])
		if err != nil {
			d.fail(ErrInvalidMetaArgument)
			return nil, d.err
		}
		frameLen = nl + 1 + int(datlen) + 2
		if d.maxSize > 0 && frameLen > d.maxSize {
			d.fail(ErrFrameTooLarge)
			return nil, d.err
		}
		if len(buf) < frameLen {
			return nil, ErrNeedMoreData
		}
		valueStart := nl + 1
		valueEnd := valueStart + int(datlen)
		if buf[valueEnd] != '\r' || buf[valueEnd+1] != '\n' {
			d.fail(ErrValueTerminator)
			return nil, d.err
		}
		m.Value = buf[valueStart:valueEnd]
	}
	return d.finishMetaFrame(buf, frameLen)
}

func (d *Decoder) finishMetaFrame(buf []byte, frameLen int) (*Frame, error) {
	d.meta.Raw = buf[:frameLen]
	d.off += frameLen
	d.frame.Protocol = ProtocolMeta
	return &d.frame, nil
}

// splitMetaLine validates spacing and printable content, returning the command
// token and [start,end) byte ranges of every token within line. The range
// slice reuses decoder storage and is valid only until the next Next call.
func (d *Decoder) splitMetaLine(line []byte) ([]byte, [][2]int, error) {
	if len(line) == 0 {
		return nil, nil, ErrIllegalWhitespace
	}
	d.nRanges = 0
	ranges := d.ranges[:0]
	i := 0
	for i < len(line) {
		start := i
		for i < len(line) && line[i] != ' ' {
			c := line[i]
			if c < 0x21 || c > 0x7e {
				return nil, nil, ErrIllegalByte
			}
			i++
		}
		if i == start {
			// Leading, trailing or repeated space.
			return nil, nil, ErrIllegalWhitespace
		}
		if d.nRanges < len(d.ranges) {
			d.ranges[d.nRanges] = [2]int{start, i}
			d.nRanges++
			ranges = d.ranges[:d.nRanges]
		} else {
			ranges = append(ranges, [2]int{start, i})
		}
		if i < len(line) {
			i++
			if i == len(line) {
				return nil, nil, ErrIllegalWhitespace
			}
		}
	}
	command := line[ranges[0][0]:ranges[0][1]]
	return command, ranges, nil
}

// classifyCommand identifies a Meta verb without string allocation.
func classifyCommand(command []byte) (isRequest, isResponse bool) {
	if len(command) == 2 {
		switch command[0] {
		case 'm':
			switch command[1] {
			case 'g', 's', 'd', 'a', 'n', 'e':
				return true, false
			}
		case 'd':
			if command[1] == 'e' {
				return true, false
			}
		case 'H':
			if command[1] == 'D' {
				return false, true
			}
		case 'N':
			if command[1] == 'S' {
				return false, true
			}
		case 'E':
			if command[1] == 'X' || command[1] == 'N' {
				return false, true
			}
		case 'M':
			if command[1] == 'F' || command[1] == 'N' || command[1] == 'E' {
				return false, true
			}
		case 'V':
			if command[1] == 'A' {
				return false, true
			}
		}
	}
	return false, false
}

func (d *Decoder) parseMetaFlags(line []byte, ranges [][2]int, kind FrameKind, m *MetaFrame) error {
	var seen0, seen1 uint64
	for _, r := range ranges {
		tok := line[r[0]:r[1]]
		letter := tok[0]
		if letter < 128 {
			word := uint(letter) / 64
			bit := uint64(1) << (uint(letter) % 64)
			if word == 0 {
				if seen0&bit != 0 {
					return ErrDuplicateFlag
				}
				seen0 |= bit
			} else {
				if seen1&bit != 0 {
					return ErrDuplicateFlag
				}
				seen1 |= bit
			}
		}

		token := MetaToken{Flag: letter, Raw: tok}
		known := letter < 128 && flagKnown(kind, letter)
		if !known && !d.cfg.PermissiveFlags {
			return ErrUnknownFlag
		}
		if known {
			token.Arity = flagArity(kind, letter)
		} else {
			token.Arity = ArityFlex
		}
		switch token.Arity {
		case ArityNone:
			if len(tok) != 1 {
				return ErrMalformedFlag
			}
		case ArityValue:
			if len(tok) < 2 {
				return ErrMalformedFlag
			}
			token.Value = tok[1:]
		case ArityFlex:
			if len(tok) > 1 {
				token.Value = tok[1:]
			}
		}
		m.Flags = append(m.Flags, token)
	}
	return nil
}

func indexNewline(b []byte) int {
	for i, c := range b {
		if c == '\n' {
			return i
		}
	}
	return -1
}

func isAllDigits(b []byte) bool {
	if len(b) == 0 {
		return false
	}
	for _, c := range b {
		if c < '0' || c > '9' {
			return false
		}
	}
	return true
}

func bEquals(b []byte, s string) bool {
	if len(b) != len(s) {
		return false
	}
	for i := range b {
		if b[i] != s[i] {
			return false
		}
	}
	return true
}
