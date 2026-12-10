package mpegts

import (
	"bytes"
	"errors"
	"fmt"
)

const (
	// PacketSize is the fixed MPEG-TS transport packet size in bytes.
	PacketSize = 188

	// SyncByte is the mandatory first byte of every transport packet.
	SyncByte byte = 0x47

	headerSize                 = 4
	adaptationLengthSize       = 1
	maxAdaptationLength        = PacketSize - headerSize - adaptationLengthSize
	maxAdaptationLengthPayload = maxAdaptationLength - 1
)

var (
	// ErrSync indicates that the packet does not begin with 0x47.
	ErrSync = errors.New("mpegts: invalid sync byte")
	// ErrPacketLength indicates that a standalone packet is not exactly 188 bytes.
	ErrPacketLength = errors.New("mpegts: invalid packet length")
	// ErrTruncated indicates that a complete 188-byte packet is unavailable.
	ErrTruncated = errors.New("mpegts: truncated transport packet")
	// ErrReservedAdaptationControl indicates adaptation_field_control value 0.
	ErrReservedAdaptationControl = errors.New("mpegts: reserved adaptation_field_control value")
	// ErrAdaptationLength indicates an adaptation field length violates the packet bounds.
	ErrAdaptationLength = errors.New("mpegts: adaptation field length out of range")
	// ErrAdaptationBounds indicates an optional adaptation field overruns its length.
	ErrAdaptationBounds = errors.New("mpegts: adaptation field optional data out of bounds")
	// ErrAdaptationExtension indicates a malformed adaptation field extension.
	ErrAdaptationExtension = errors.New("mpegts: malformed adaptation field extension")
	// ErrIllegalStuffing indicates that declared stuffing bytes are not 0xff.
	ErrIllegalStuffing = errors.New("mpegts: illegal adaptation stuffing byte")
	// ErrEncode indicates that a Packet cannot be encoded into 188 bytes.
	ErrEncode = errors.New("mpegts: cannot encode packet")
)

// Rejection describes a structurally invalid transport unit and its stream offset.
type Rejection struct {
	// Offset is the absolute stream offset of the rejected packet candidate.
	Offset int64
	// FieldOffset is the zero-based byte offset inside the 188-byte packet.
	FieldOffset int
	// Reason is the sentinel or wrapped validation error.
	Reason error
}

func (r *Rejection) Error() string {
	if r == nil {
		return "mpegts: nil rejection"
	}
	if r.Reason == nil {
		return fmt.Sprintf("mpegts: rejected packet at stream offset %d", r.Offset)
	}
	return fmt.Sprintf("mpegts: rejected packet at stream offset %d, packet byte %d: %v",
		r.Offset, r.FieldOffset, r.Reason)
}

// Unwrap exposes the underlying validation error for errors.Is.
func (r *Rejection) Unwrap() error { return r.Reason }

func newRejection(offset int64, fieldOffset int, reason error) *Rejection {
	return &Rejection{Offset: offset, FieldOffset: fieldOffset, Reason: reason}
}

// PID is the 13-bit MPEG-TS packet identifier.
type PID uint16

// ScramblingControl is the 2-bit transport_scrambling_control value.
type ScramblingControl uint8

const (
	ScramblingUnscrambled ScramblingControl = 0
	ScramblingReserved1   ScramblingControl = 1
	ScramblingEvenKey     ScramblingControl = 2
	ScramblingOddKey      ScramblingControl = 3
)

// AdaptationControl is the 2-bit adaptation_field_control value.
type AdaptationControl uint8

const (
	AdaptationReserved        AdaptationControl = 0
	AdaptationPayloadOnly     AdaptationControl = 1
	AdaptationFieldOnly       AdaptationControl = 2
	AdaptationFieldAndPayload AdaptationControl = 3
)

// HasAdaptation reports whether the control value carries an adaptation field.
func (a AdaptationControl) HasAdaptation() bool {
	return a == AdaptationFieldOnly || a == AdaptationFieldAndPayload
}

// HasPayload reports whether the control value carries a payload.
func (a AdaptationControl) HasPayload() bool {
	return a == AdaptationPayloadOnly || a == AdaptationFieldAndPayload
}

// PCR is a decoded Program Clock Reference.
type PCR struct {
	Base      uint64
	Extension uint16
	Reserved  uint8
}

// ClockTicks returns the PCR in 27 MHz ticks: base is 90 kHz and extension is 27 MHz.
func (p PCR) ClockTicks() uint64 {
	return p.Base*300 + uint64(p.Extension)
}

func decodePCR(b []byte) PCR {
	return PCR{
		Base: uint64(b[0])<<25 | uint64(b[1])<<17 | uint64(b[2])<<9 |
			uint64(b[3])<<1 | uint64(b[4])>>7,
		Reserved:  (b[4] >> 1) & 0x3f,
		Extension: uint16(b[4]&0x01)<<8 | uint16(b[5]),
	}
}

func (p PCR) appendTo(dst []byte) []byte {
	reserved := p.Reserved & 0x3f
	if reserved == 0 {
		reserved = 0x3f
	}
	var encoded [6]byte
	encoded[0] = byte(p.Base >> 25)
	encoded[1] = byte(p.Base >> 17)
	encoded[2] = byte(p.Base >> 9)
	encoded[3] = byte(p.Base >> 1)
	encoded[4] = byte(p.Base<<7) | reserved<<1 | byte((p.Extension>>8)&0x01)
	encoded[5] = byte(p.Extension)
	return append(dst, encoded[:]...)
}

// LTWOffset is the adaptation extension LTW field.
type LTWOffset struct {
	OffsetFlag bool
	Offset     uint16
}

func decodeLTW(b []byte) *LTWOffset {
	return &LTWOffset{
		OffsetFlag: b[0]&0x80 != 0,
		Offset:     uint16(b[0]&0x7f)<<8 | uint16(b[1]),
	}
}

func (l *LTWOffset) appendTo(dst []byte) []byte {
	var encoded [2]byte
	encoded[0] = byte(l.Offset>>8) & 0x7f
	encoded[1] = byte(l.Offset)
	if l.OffsetFlag {
		encoded[0] |= 0x80
	}
	return append(dst, encoded[:]...)
}

// SeamlessSplice is the adaptation extension seamless_splice field.
type SeamlessSplice struct {
	SpliceType uint8
	DTSNextAU  uint64
	MarkerBits bool
}

func decodeSeamlessSplice(b []byte) *SeamlessSplice {
	return &SeamlessSplice{
		SpliceType: uint8(b[0] >> 4),
		DTSNextAU: uint64(b[0]&0x0e)<<29 |
			uint64(b[1])<<22 |
			uint64(b[2]>>1)<<15 |
			uint64(b[3])<<7 |
			uint64(b[4]>>1),
		MarkerBits: b[0]&0x01 != 0 && b[2]&0x01 != 0 && b[4]&0x01 != 0,
	}
}

func (s *SeamlessSplice) appendTo(dst []byte) []byte {
	var encoded [5]byte
	markers := byte(0x01)
	if !s.MarkerBits {
		markers = 0
	}
	encoded[0] = s.SpliceType<<4 | byte(s.DTSNextAU>>29)&0x0e | markers
	encoded[1] = byte(s.DTSNextAU >> 22)
	encoded[2] = byte(s.DTSNextAU>>15)<<1 | markers
	encoded[3] = byte(s.DTSNextAU >> 7)
	encoded[4] = byte(s.DTSNextAU)<<1 | markers
	return append(dst, encoded[:]...)
}

// AdaptationExtension contains the optional MPEG-TS adaptation field extension.
type AdaptationExtension struct {
	Flags          byte
	LTW            *LTWOffset
	PiecewiseRate  *uint32
	SeamlessSplice *SeamlessSplice
}

func (e *AdaptationExtension) marshal() ([]byte, error) {
	if e == nil {
		return nil, nil
	}
	content := make([]byte, 0, 16)
	flags := e.Flags & 0x1f
	if flags == 0 {
		flags = 0x1f
	}
	if e.LTW != nil {
		flags |= 0x80
	}
	if e.PiecewiseRate != nil {
		flags |= 0x40
	}
	if e.SeamlessSplice != nil {
		flags |= 0x20
	}
	content = append(content, flags)
	if e.LTW != nil {
		content = e.LTW.appendTo(content)
	}
	if e.PiecewiseRate != nil {
		rate := *e.PiecewiseRate & 0x3fffff
		content = append(content, byte(rate>>16), byte(rate>>8), byte(rate))
	}
	if e.SeamlessSplice != nil {
		content = e.SeamlessSplice.appendTo(content)
	}
	if len(content) > 255 {
		return nil, fmt.Errorf("%w: extension content is %d bytes", ErrEncode, len(content))
	}
	return content, nil
}

// AdaptationField is a decoded or encodable MPEG-TS adaptation field.
type AdaptationField struct {
	Length                   int
	DiscontinuityIndicator   bool
	RandomAccessIndicator    bool
	ElementaryStreamPriority bool
	PCR                      *PCR
	OPCR                     *PCR
	SpliceCountdown          *int8
	HasPrivateData           bool
	PrivateData              []byte
	Extension                *AdaptationExtension
	Stuffing                 []byte
}

func (a *AdaptationField) marshal() ([]byte, error) {
	if a == nil {
		return nil, nil
	}
	var content []byte
	hasBody := a.Length > 0 || a.DiscontinuityIndicator || a.RandomAccessIndicator ||
		a.ElementaryStreamPriority || a.PCR != nil || a.OPCR != nil ||
		a.SpliceCountdown != nil || a.HasPrivateData || len(a.PrivateData) > 0 ||
		a.Extension != nil || len(a.Stuffing) > 0
	if hasBody {
		content = make([]byte, 0, a.Length+1)
		var flags byte
		if a.DiscontinuityIndicator {
			flags |= 0x80
		}
		if a.RandomAccessIndicator {
			flags |= 0x40
		}
		if a.ElementaryStreamPriority {
			flags |= 0x20
		}
		if a.PCR != nil {
			flags |= 0x10
		}
		if a.OPCR != nil {
			flags |= 0x08
		}
		if a.SpliceCountdown != nil {
			flags |= 0x04
		}
		if a.HasPrivateData || len(a.PrivateData) > 0 {
			flags |= 0x02
		}
		if a.Extension != nil {
			flags |= 0x01
		}
		content = append(content, flags)
		if a.PCR != nil {
			content = a.PCR.appendTo(content)
		}
		if a.OPCR != nil {
			content = a.OPCR.appendTo(content)
		}
		if a.SpliceCountdown != nil {
			content = append(content, byte(*a.SpliceCountdown))
		}
		if a.HasPrivateData || len(a.PrivateData) > 0 {
			if len(a.PrivateData) > 255 {
				return nil, fmt.Errorf("%w: private data is %d bytes", ErrEncode, len(a.PrivateData))
			}
			content = append(content, byte(len(a.PrivateData)))
			content = append(content, a.PrivateData...)
		}
		if a.Extension != nil {
			extension, err := a.Extension.marshal()
			if err != nil {
				return nil, err
			}
			content = append(content, byte(len(extension)))
			content = append(content, extension...)
		}
		content = append(content, a.Stuffing...)
	}
	if len(content) > maxAdaptationLength {
		return nil, fmt.Errorf("%w: adaptation content is %d bytes", ErrEncode, len(content))
	}
	field := make([]byte, 0, len(content)+1)
	field = append(field, byte(len(content)))
	field = append(field, content...)
	return field, nil
}

// Packet is one decoded 188-byte MPEG-TS packet.
type Packet struct {
	Raw               [PacketSize]byte
	TEI               bool
	PayloadUnitStart  bool
	TransportPriority bool
	PID               PID
	ScramblingControl ScramblingControl
	AdaptationControl AdaptationControl
	ContinuityCounter uint8
	Adaptation        *AdaptationField
	Payload           []byte
	Continuity        []ContinuityEvent
}

// DecodePacket validates and decodes exactly one 188-byte packet.
// It never panics on malformed input; all failures are returned as *Rejection.
func DecodePacket(data []byte) (*Packet, error) {
	if len(data) != PacketSize {
		if len(data) < PacketSize {
			return nil, newRejection(0, 0, fmt.Errorf("%w: got %d bytes", ErrTruncated, len(data)))
		}
		return nil, newRejection(0, 0, fmt.Errorf("%w: got %d bytes", ErrPacketLength, len(data)))
	}

	var raw [PacketSize]byte
	copy(raw[:], data)
	if raw[0] != SyncByte {
		return nil, newRejection(0, 0, fmt.Errorf("%w: 0x%02x", ErrSync, raw[0]))
	}

	packet := &Packet{Raw: raw}
	first := raw[1]
	packet.TEI = first&0x80 != 0
	packet.PayloadUnitStart = first&0x40 != 0
	packet.TransportPriority = first&0x20 != 0
	packet.PID = PID(uint16(first&0x1f)<<8 | uint16(raw[2]))
	packet.ScramblingControl = ScramblingControl(raw[3] >> 6)
	packet.AdaptationControl = AdaptationControl((raw[3] >> 4) & 0x03)
	packet.ContinuityCounter = raw[3] & 0x0f

	switch packet.AdaptationControl {
	case AdaptationReserved:
		return nil, newRejection(0, 3, ErrReservedAdaptationControl)
	case AdaptationPayloadOnly:
		packet.Payload = packet.Raw[headerSize:]
	case AdaptationFieldOnly, AdaptationFieldAndPayload:
		adaptation, rejection := parseAdaptation(&packet.Raw, packet.AdaptationControl)
		if rejection != nil {
			return nil, rejection
		}
		packet.Adaptation = adaptation
		if packet.AdaptationControl == AdaptationFieldAndPayload {
			payloadStart := headerSize + adaptationLengthSize + adaptation.Length
			packet.Payload = packet.Raw[payloadStart:]
		}
	default:
		return nil, newRejection(0, 3, fmt.Errorf("%w: %d", ErrReservedAdaptationControl, packet.AdaptationControl))
	}

	return packet, nil
}

func parseAdaptation(raw *[PacketSize]byte, control AdaptationControl) (*AdaptationField, *Rejection) {
	length := int(raw[4])
	if length > maxAdaptationLength {
		return nil, newRejection(0, 4, fmt.Errorf("%w: length %d exceeds %d",
			ErrAdaptationLength, length, maxAdaptationLength))
	}
	switch control {
	case AdaptationFieldOnly:
		if length != maxAdaptationLength {
			return nil, newRejection(0, 4, fmt.Errorf("%w: adaptation-only requires %d, got %d",
				ErrAdaptationLength, maxAdaptationLength, length))
		}
	case AdaptationFieldAndPayload:
		if length > maxAdaptationLengthPayload {
			return nil, newRejection(0, 4, fmt.Errorf("%w: adaptation plus payload requires length <= %d, got %d",
				ErrAdaptationLength, maxAdaptationLengthPayload, length))
		}
	}

	contentStart := headerSize + adaptationLengthSize
	contentEnd := contentStart + length
	content := raw[contentStart:contentEnd]
	field := &AdaptationField{Length: length}
	if length == 0 {
		return field, nil
	}

	flags := content[0]
	field.DiscontinuityIndicator = flags&0x80 != 0
	field.RandomAccessIndicator = flags&0x40 != 0
	field.ElementaryStreamPriority = flags&0x20 != 0
	pos := 1

	if flags&0x10 != 0 {
		if pos+6 > length {
			return nil, newRejection(int64(contentStart+pos), 5+pos,
				fmt.Errorf("%w: PCR needs 6 bytes at adaptation offset %d", ErrAdaptationBounds, pos))
		}
		pcr := decodePCR(content[pos : pos+6])
		field.PCR = &pcr
		pos += 6
	}
	if flags&0x08 != 0 {
		if pos+6 > length {
			return nil, newRejection(int64(contentStart+pos), 5+pos,
				fmt.Errorf("%w: OPCR needs 6 bytes at adaptation offset %d", ErrAdaptationBounds, pos))
		}
		opcr := decodePCR(content[pos : pos+6])
		field.OPCR = &opcr
		pos += 6
	}
	if flags&0x04 != 0 {
		if pos+1 > length {
			return nil, newRejection(int64(contentStart+pos), 5+pos, ErrAdaptationBounds)
		}
		spliceCountdown := int8(content[pos])
		field.SpliceCountdown = &spliceCountdown
		pos++
	}
	if flags&0x02 != 0 {
		if pos >= length {
			return nil, newRejection(int64(contentStart+pos), 5+pos, ErrAdaptationBounds)
		}
		privateLength := int(content[pos])
		pos++
		if pos+privateLength > length {
			return nil, newRejection(int64(contentStart+pos), 5+pos,
				fmt.Errorf("%w: private data length %d at offset %d", ErrAdaptationBounds, privateLength, pos))
		}
		field.HasPrivateData = true
		field.PrivateData = content[pos : pos+privateLength]
		pos += privateLength
	}
	if flags&0x01 != 0 {
		if pos >= length {
			return nil, newRejection(int64(contentStart+pos), 5+pos, ErrAdaptationBounds)
		}
		extensionLength := int(content[pos])
		pos++
		extensionStart := pos
		extensionEnd := pos + extensionLength
		if extensionLength == 0 || extensionEnd > length {
			return nil, newRejection(int64(contentStart+pos-1), 5+pos-1,
				fmt.Errorf("%w: extension length %d at adaptation offset %d",
					ErrAdaptationExtension, extensionLength, pos-1))
		}
		extension, rejection := parseAdaptationExtension(
			content[extensionStart:extensionEnd], contentStart+extensionStart)
		if rejection != nil {
			return nil, rejection
		}
		field.Extension = extension
		pos = extensionEnd
	}

	stuffingStart := pos
	for ; pos < length; pos++ {
		if content[pos] != 0xff {
			return nil, newRejection(int64(contentStart+pos), contentStart+pos,
				fmt.Errorf("%w at packet byte %d: 0x%02x", ErrIllegalStuffing, contentStart+pos, content[pos]))
		}
	}
	field.Stuffing = content[stuffingStart:length]
	return field, nil
}

func parseAdaptationExtension(b []byte, absoluteOffset int) (*AdaptationExtension, *Rejection) {
	if len(b) < 1 {
		return nil, newRejection(int64(absoluteOffset), absoluteOffset, ErrAdaptationExtension)
	}
	extension := &AdaptationExtension{Flags: b[0]}
	pos := 1
	if b[0]&0x80 != 0 {
		if pos+2 > len(b) {
			return nil, newRejection(int64(absoluteOffset+pos), absoluteOffset+pos, ErrAdaptationBounds)
		}
		extension.LTW = decodeLTW(b[pos : pos+2])
		pos += 2
	}
	if b[0]&0x40 != 0 {
		if pos+3 > len(b) {
			return nil, newRejection(int64(absoluteOffset+pos), absoluteOffset+pos, ErrAdaptationBounds)
		}
		rate := uint32(b[pos])<<16 | uint32(b[pos+1])<<8 | uint32(b[pos+2])
		extension.PiecewiseRate = &rate
		pos += 3
	}
	if b[0]&0x20 != 0 {
		if pos+5 > len(b) {
			return nil, newRejection(int64(absoluteOffset+pos), absoluteOffset+pos, ErrAdaptationBounds)
		}
		extension.SeamlessSplice = decodeSeamlessSplice(b[pos : pos+5])
		pos += 5
	}
	return extension, nil
}

// Encode writes the packet as exactly 188 bytes into dst and returns dst[:PacketSize].
// The destination must have capacity for at least PacketSize bytes.
func (p *Packet) Encode(dst []byte) ([]byte, error) {
	if p == nil {
		return nil, fmt.Errorf("%w: nil packet", ErrEncode)
	}
	if len(dst) < PacketSize {
		return nil, fmt.Errorf("%w: destination has %d bytes, need %d", ErrEncode, len(dst), PacketSize)
	}
	if p.PID > 0x1fff {
		return nil, fmt.Errorf("%w: PID %d exceeds 13 bits", ErrEncode, p.PID)
	}
	if p.ContinuityCounter > 0x0f {
		return nil, fmt.Errorf("%w: continuity counter %d exceeds 4 bits", ErrEncode, p.ContinuityCounter)
	}
	if p.AdaptationControl > AdaptationFieldAndPayload {
		return nil, fmt.Errorf("%w: invalid adaptation control %d", ErrEncode, p.AdaptationControl)
	}

	out := dst[:PacketSize]
	for i := range out {
		out[i] = 0
	}
	out[0] = SyncByte
	var first byte
	if p.TEI {
		first |= 0x80
	}
	if p.PayloadUnitStart {
		first |= 0x40
	}
	if p.TransportPriority {
		first |= 0x20
	}
	first |= byte(p.PID>>8) & 0x1f
	out[1] = first
	out[2] = byte(p.PID)
	out[3] = byte(p.ScramblingControl)<<6 |
		byte(p.AdaptationControl)<<4 |
		p.ContinuityCounter&0x0f

	if !p.AdaptationControl.HasAdaptation() {
		if p.Adaptation != nil {
			return nil, fmt.Errorf("%w: adaptation field present but control is %d",
				ErrEncode, p.AdaptationControl)
		}
		if len(p.Payload) != PacketSize-headerSize {
			return nil, fmt.Errorf("%w: payload length %d does not fill packet", ErrEncode, len(p.Payload))
		}
		copy(out[headerSize:], p.Payload)
		return out, nil
	}

	adaptation, err := p.Adaptation.marshal()
	if err != nil {
		return nil, err
	}
	if p.AdaptationControl == AdaptationFieldOnly {
		needed := PacketSize - headerSize
		if len(adaptation) < needed {
			padding := needed - len(adaptation)
			adaptation = append(adaptation, bytes.Repeat([]byte{0xff}, padding)...)
			adaptation[0] = byte(maxAdaptationLength)
		}
		if len(adaptation) != needed {
			return nil, fmt.Errorf("%w: adaptation-only field is %d bytes, need %d",
				ErrEncode, len(adaptation), needed)
		}
		if len(p.Payload) != 0 {
			return nil, fmt.Errorf("%w: adaptation-only packet must not contain payload", ErrEncode)
		}
		copy(out[headerSize:], adaptation)
		return out, nil
	}

	if len(adaptation)-1 > maxAdaptationLengthPayload {
		return nil, fmt.Errorf("%w: adaptation length %d exceeds %d",
			ErrEncode, len(adaptation)-1, maxAdaptationLengthPayload)
	}
	payloadStart := headerSize + len(adaptation)
	if len(p.Payload) != PacketSize-payloadStart {
		return nil, fmt.Errorf("%w: payload length %d does not match fixed packet remainder %d",
			ErrEncode, len(p.Payload), PacketSize-payloadStart)
	}
	copy(out[headerSize:], adaptation)
	copy(out[payloadStart:], p.Payload)
	return out, nil
}

// EncodeArray returns the packet as a fixed-size array.
func (p *Packet) EncodeArray() ([PacketSize]byte, error) {
	var encoded [PacketSize]byte
	_, err := p.Encode(encoded[:])
	return encoded, err
}

// MarshalBinary implements encoding.BinaryMarshaler.
func (p *Packet) MarshalBinary() ([]byte, error) {
	encoded := make([]byte, PacketSize)
	_, err := p.Encode(encoded)
	return encoded, err
}
