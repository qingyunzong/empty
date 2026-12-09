package tplcodec

import "bytes"

// Wire layout sizes and the fixed frame preamble.
const (
	// Preamble0 and Preamble1 mark the start of every frame.
	Preamble0 byte = 0xA5
	Preamble1 byte = 0x5A

	// PreambleSize is the two-byte magic marker.
	PreambleSize = 2
	// LengthFieldSize is the uint32 frame length that follows the preamble.
	LengthFieldSize = 4
	// FrameHeaderSize covers preamble, length and the eight-byte message header.
	FrameHeaderSize = 14
	// DimensionHeaderSize is the uint16 block length plus uint32 entry count of
	// every repeating group.
	DimensionHeaderSize = 6
	// VarLengthSize is the uint16 prefix of every variable-length field.
	VarLengthSize = 2

	// MaxFrameSize is the hard ceiling for frameLength. Frames claiming more are
	// rejected and the stream is resynchronized at the next preamble.
	MaxFrameSize = 1 << 16
)

// Preamble returns the two frame marker bytes.
func Preamble() [PreambleSize]byte {
	return [PreambleSize]byte{Preamble0, Preamble1}
}

var preamble = Preamble()

// Decoder is a streaming, allocation-free frame parser. Feed arbitrary
// socket/pipe chunks into Write and call Next repeatedly; Next returns true
// after one complete frame has been dispatched to the Visitor.
//
// A Decoder owns a fixed [MaxFrameSize]byte buffer allocated once at
// construction. No Decoder method allocates on the heap while decoding.
//
// Decoder is not safe for concurrent use. The Schema it reads is.
type Decoder struct {
	schema  *Schema
	visitor Visitor
	buf     [MaxFrameSize]byte
	n       int
	err     error
}

// NewDecoder builds a decoder bound to schema and visitor. Both arguments are
// required; passing nil is a programming error and panics immediately rather
// than on the data path.
func NewDecoder(schema *Schema, visitor Visitor) *Decoder {
	if schema == nil {
		panic("tplcodec: NewDecoder requires a non-nil schema")
	}
	if visitor == nil {
		panic("tplcodec: NewDecoder requires a non-nil visitor")
	}
	return &Decoder{schema: schema, visitor: visitor}
}

// Reset discards every buffered byte and the recorded error.
func (d *Decoder) Reset() {
	d.n = 0
	d.err = nil
}

// Err returns the error produced by the most recent Next or Write call. A
// successful Next clears it. Errors do not invalidate the decoder: after an
// error the stream has already been resynchronized to the next preamble when
// one is available, so callers may keep feeding bytes and calling Next.
func (d *Decoder) Err() error { return d.err }

// Buffered reports how many undecoded bytes are currently held.
func (d *Decoder) Buffered() int { return d.n }

// Write appends a transport chunk. It returns the number of bytes consumed
// plus an error when the stream cannot make progress:
//
//   - ErrBufferFull is returned with zero bytes consumed when a complete
//     frame is already buffered; call Next until it returns false, then write
//     the same chunk again.
//   - ErrFrameTooLarge is returned when the partial frame at the buffer head
//     can never fit MaxFrameSize. The oversized prefix is dropped on the
//     following Next.
func (d *Decoder) Write(p []byte) (int, error) {
	if len(p) == 0 {
		return 0, nil
	}
	// Drop any leading garbage retained from a previous short, preamble-less
	// buffer so the incoming chunk can begin a fresh frame.
	if d.n > 0 && !bytes.HasPrefix(d.buf[:d.n], preamble[:]) {
		d.skipToPreamble()
	}

	room := len(d.buf) - d.n
	if len(p) <= room {
		d.n += copy(d.buf[d.n:], p)
		return len(p), nil
	}

	// No room for the whole chunk. If a valid frame is already complete the
	// caller must drain it before more transport data can be accepted.
	if d.n >= PreambleSize+LengthFieldSize {
		frameLength := int(readU32(d.buf[PreambleSize:]))
		if frameLength >= FrameHeaderSize && frameLength <= MaxFrameSize && frameLength <= d.n {
			d.err = ErrBufferFull
			return 0, ErrBufferFull
		}
	}

	// Anything filling the buffer without a valid prefix is an oversized frame.
	copy(d.buf[d.n:], p[:room])
	d.n = len(d.buf)
	d.err = ErrFrameTooLarge
	return room, ErrFrameTooLarge
}

// Next parses one complete frame. It returns true after the Visitor has been
// driven through the frame, and false when more bytes are required or a
// recoverable error occurred; inspect Err in the false case. Partial frames
// stay buffered until a later Write completes them.
func (d *Decoder) Next() bool {
	d.err = nil

	if d.n < FrameHeaderSize {
		d.compactToPreamble()
		return false
	}
	if !bytes.HasPrefix(d.buf[:d.n], preamble[:]) {
		d.err = ErrMalformedFrame
		d.skipToPreamble()
		return false
	}

	frameLength := int(readU32(d.buf[PreambleSize:]))
	if frameLength < FrameHeaderSize {
		d.err = ErrMalformedFrame
		d.skipToPreamble()
		return false
	}
	if frameLength > MaxFrameSize {
		d.err = ErrFrameTooLarge
		d.skipToPreamble()
		return false
	}
	if d.n < frameLength {
		return false // half packet: wait for the remaining shards.
	}

	err := d.parseFrame(d.buf[:frameLength])
	d.consume(frameLength)
	if err != nil {
		d.err = err
		d.compactToPreamble()
		return false
	}
	// A successful parse leaves zero or more complete/partial frames behind;
	// valid frames always start with the preamble, so no compaction is needed
	// and a trailing first-marker byte must be preserved.
	return true
}

// parseFrame validates the message header and walks the template body.
func (d *Decoder) parseFrame(frame []byte) error {
	templateID := readU16(frame[6:8])
	schemaID := readU16(frame[8:10])
	version := readU16(frame[10:12])
	// frame[12:14] is reserved padding.

	if schemaID != d.schema.id {
		return ErrUnknownSchema
	}
	template, ok := d.schema.lookup(templateID)
	if !ok {
		return ErrUnknownTemplate
	}

	body := frame[FrameHeaderSize:]
	if len(body) < template.BlockLength {
		return ErrBlockTooShort
	}

	d.visitor.OnMessage(template, schemaID, version)

	rootEnd := FrameHeaderSize + template.BlockLength
	if err := d.parseFields(template.Fields, frame, FrameHeaderSize, rootEnd); err != nil {
		return err
	}
	pos := rootEnd
	for _, group := range template.Groups {
		var err error
		if pos, err = d.parseGroup(group, frame, pos, len(frame), 1); err != nil {
			return err
		}
	}
	for _, vf := range template.VarFields {
		var err error
		if pos, err = d.parseVar(vf, frame, pos, len(frame)); err != nil {
			return err
		}
	}
	return nil
}

// parseGroup walks one repeating group and its nested content.
func (d *Decoder) parseGroup(g GroupSpec, frame []byte, pos, frameEnd, depth int) (int, error) {
	if depth > MaxGroupDepth {
		return pos, ErrGroupDepth
	}
	if pos+DimensionHeaderSize > frameEnd {
		return pos, ErrTruncatedGroup
	}

	entryBlockLength := int(readU16(frame[pos:]))
	count := readU32(frame[pos+2:])
	pos += DimensionHeaderSize

	// Front-loaded minimum-size defense: a block smaller than the template
	// minimum can never hold the declared fixed fields.
	if entryBlockLength < g.BlockLength {
		return pos, ErrBlockTooShort
	}

	// Overflow-safe count*blockLength budget, checked against the bytes that
	// are actually present in the frame.
	remaining := frameEnd - pos
	if _, ok := groupBudget(count, entryBlockLength, remaining); !ok {
		return pos, ErrGroupBudget
	}

	d.visitor.OnGroupStart(g, count)
	for index := uint32(0); index < count; index++ {
		regionEnd := pos + entryBlockLength
		if regionEnd > frameEnd {
			return pos, ErrGroupBudget
		}
		d.visitor.OnEntryStart(g, index, uint16(entryBlockLength))
		if err := d.parseFields(g.Fields, frame, pos, regionEnd); err != nil {
			return pos, err
		}
		pos = regionEnd
		for _, nested := range g.Groups {
			var err error
			if pos, err = d.parseGroup(nested, frame, pos, frameEnd, depth+1); err != nil {
				return pos, err
			}
		}
		for _, vf := range g.VarFields {
			var err error
			if pos, err = d.parseVar(vf, frame, pos, frameEnd); err != nil {
				return pos, err
			}
		}
		d.visitor.OnEntryEnd(g, index)
	}
	d.visitor.OnGroupEnd(g)

	return pos, nil
}

// groupBudget returns count*block when the product fits within remaining,
// without ever performing an overflowing multiplication. It uses the
// identity count*block <= remaining  <=>  count <= remaining/block (block>0).
func groupBudget(count uint32, block, remaining int) (int, bool) {
	if block == 0 {
		return 0, true
	}
	if remaining < 0 || uint64(count) > uint64(remaining)/uint64(block) {
		return 0, false
	}
	return int(uint64(count) * uint64(block)), true
}

// parseFields dispatches the fixed fields of one block region.
func (d *Decoder) parseFields(fields []FieldSpec, frame []byte, base, regionEnd int) error {
	for _, f := range fields {
		width, err := fieldWidth(f)
		if err != nil {
			return err
		}
		start := base + f.Offset
		end := start + width
		if start < base || end > regionEnd || end > len(frame) {
			return ErrFieldOutOfBounds
		}
		d.visitor.OnField(f, frame[start:end])
	}
	return nil
}

// parseVar dispatches one length-prefixed variable field.
func (d *Decoder) parseVar(vf VarFieldSpec, frame []byte, pos, frameEnd int) (int, error) {
	if pos+VarLengthSize > frameEnd {
		return pos, ErrVarDataOutOfBounds
	}
	size := int(readU16(frame[pos:]))
	pos += VarLengthSize
	if pos+size > frameEnd {
		return pos, ErrVarDataOutOfBounds
	}
	d.visitor.OnVarField(vf, frame[pos:pos+size])
	return pos + size, nil
}

// consume drops the first k buffered bytes, keeping any trailing frame data.
func (d *Decoder) consume(k int) {
	if k <= 0 {
		return
	}
	if k >= d.n {
		d.n = 0
		return
	}
	d.n = copy(d.buf[:], d.buf[k:d.n])
}

// compactToPreamble drops leading garbage while preserving a potential split
// preamble in the final PreambleSize-1 bytes.
func (d *Decoder) compactToPreamble() {
	if d.n == 0 || bytes.HasPrefix(d.buf[:d.n], preamble[:]) {
		return
	}
	d.skipToPreamble()
}

// skipToPreamble moves the buffer to the next preamble occurrence. When none
// exists it retains only the last byte, which could be the first half of a
// preamble split across two Write calls.
func (d *Decoder) skipToPreamble() {
	if d.n == 0 {
		return
	}
	idx := bytes.Index(d.buf[:d.n], preamble[:])
	if idx < 0 {
		// Retain the tail only when it is the first half of a preamble that may
		// be completed by the next Write; ordinary garbage is dropped entirely.
		keep := 0
		if d.buf[d.n-1] == Preamble0 {
			keep = 1
		}
		if keep > 0 {
			copy(d.buf[:keep], d.buf[d.n-keep:])
		}
		d.n = keep
		return
	}
	if idx > 0 {
		d.n = copy(d.buf[:], d.buf[idx:d.n])
	}
}
