package ccsds

import (
	"fmt"
)

const (
	// PrimaryHeaderSize is the fixed CCSDS Space Packet primary-header size.
	PrimaryHeaderSize = 6

	// APIDCount is the number of values representable by the 11-bit APID field.
	APIDCount = 1 << 11

	// APIDMask masks the 11-bit APID field.
	APIDMask = APIDCount - 1

	// SequenceCountModulus is the wrap modulus of the 14-bit sequence count.
	SequenceCountModulus = 1 << 14

	// SequenceCountMask masks the 14-bit sequence-count field.
	SequenceCountMask = SequenceCountModulus - 1

	// MinDataFieldSize follows from Packet Data Length = data size - 1 and PDL >= 0.
	MinDataFieldSize = 1

	// MaxDataFieldSize follows from the 16-bit Packet Data Length field (65535 + 1).
	MaxDataFieldSize = 1 << 16

	// MinPacketSize is six header octets plus one data octet.
	MinPacketSize = PrimaryHeaderSize + MinDataFieldSize

	// MaxPacketSize is six header octets plus 65536 data octets.
	MaxPacketSize = PrimaryHeaderSize + MaxDataFieldSize
)

// SequenceFlags is the two-bit Packet Sequence Control grouping field.
type SequenceFlags uint8

const (
	// FlagsContinuation (00) is a middle segment of a segmented logical packet.
	FlagsContinuation SequenceFlags = 0b00

	// FlagsFirst (01) is the first segment of a segmented logical packet.
	FlagsFirst SequenceFlags = 0b01

	// FlagsLast (10) is the final segment of a segmented logical packet.
	FlagsLast SequenceFlags = 0b10

	// FlagsUnsegmented (11) is a complete standalone Space Packet.
	FlagsUnsegmented SequenceFlags = 0b11
)

// String returns the canonical CCSDS flag name.
func (f SequenceFlags) String() string {
	switch f {
	case FlagsContinuation:
		return "continuation"
	case FlagsFirst:
		return "first"
	case FlagsLast:
		return "last"
	case FlagsUnsegmented:
		return "unsegmented"
	default:
		return fmt.Sprintf("unknown(%d)", uint8(f))
	}
}

// Valid reports whether the two-bit encoding is one of the four CCSDS states.
// Every value stored in two bits is valid on the wire; this method is useful
// for constructed values.
func (f SequenceFlags) Valid() bool {
	return f <= FlagsUnsegmented
}

// Header is the decoded six-octet CCSDS primary header.
type Header struct {
	// Version is the 3-bit version number. CCSDS Space Packets require zero.
	Version uint8

	// PacketType is the 1-bit type: zero telemetry, one telecommand.
	PacketType uint8

	// SecondaryHeader reports the Secondary Header Flag.
	SecondaryHeader bool

	// APID is the 11-bit Application Process Identifier.
	APID uint16

	// Flags is the two-bit sequence grouping state.
	Flags SequenceFlags

	// SequenceCount is the 14-bit per-APID packet sequence count.
	SequenceCount uint16

	// PacketDataLength is the raw 16-bit PDL field, i.e. data size minus one.
	PacketDataLength uint16
}

// DataFieldSize returns the Packet Data Field size in octets.
func (h Header) DataFieldSize() int {
	return int(h.PacketDataLength) + 1
}

// TotalSize returns the complete encoded Space Packet size in octets.
func (h Header) TotalSize() int {
	return PrimaryHeaderSize + h.DataFieldSize()
}

// Packet is a decoded or constructed Space Packet. Data is the complete
// Packet Data Field, including any optional secondary header.
type Packet struct {
	Header
	Data []byte
}

// NewPacket constructs a protocol-consistent packet. The supplied data is
// copied so later caller mutations cannot change the packet.
func NewPacket(apid uint16, flags SequenceFlags, sequenceCount uint16, data []byte) (*Packet, error) {
	dataSize := len(data)
	if dataSize < MinDataFieldSize || dataSize > MaxDataFieldSize {
		return nil, fmt.Errorf("%w: data field length %d outside [%d,%d]",
			ErrBadLength, dataSize, MinDataFieldSize, MaxDataFieldSize)
	}
	if apid > APIDMask || sequenceCount > SequenceCountMask {
		return nil, fmt.Errorf("%w: APID or sequence count outside 14/11-bit range", ErrBadLength)
	}
	if !flags.Valid() {
		return nil, fmt.Errorf("%w: sequence flags %d", ErrInvalidSequenceTransition, uint8(flags))
	}
	copied := append(make([]byte, 0, dataSize), data...)
	return &Packet{
		Header: Header{
			Version:          0,
			APID:             apid,
			Flags:            flags,
			SequenceCount:    sequenceCount,
			PacketDataLength: uint16(dataSize - 1),
		},
		Data: copied,
	}, nil
}

// UnmarshalHeader decodes exactly six bytes without performing policy
// validation. It never panics for a short or malformed slice.
func UnmarshalHeader(raw []byte) (Header, error) {
	if len(raw) < PrimaryHeaderSize {
		return Header{}, fmt.Errorf("%w: have %d bytes, need %d",
			ErrShortHeader, len(raw), PrimaryHeaderSize)
	}
	return Header{
		Version:          raw[0] >> 5,
		PacketType:       (raw[0] >> 4) & 0x01,
		SecondaryHeader:  raw[0]&0x08 != 0,
		APID:             uint16(raw[0]&0x07)<<8 | uint16(raw[1]),
		Flags:            SequenceFlags(raw[2] >> 6),
		SequenceCount:    uint16(raw[2]&0x3F)<<8 | uint16(raw[3]),
		PacketDataLength: uint16(raw[4])<<8 | uint16(raw[5]),
	}, nil
}

// MarshalHeader encodes h into dst. If dst is too short or a field is out
// of range, it returns an error and writes nothing.
func MarshalHeader(h Header, dst []byte) error {
	if len(dst) < PrimaryHeaderSize {
		return fmt.Errorf("%w: destination has %d bytes, need %d",
			ErrShortHeader, len(dst), PrimaryHeaderSize)
	}
	if h.Version > 0x07 || h.PacketType > 0x01 {
		return fmt.Errorf("%w: version/type bits out of range", ErrBadLength)
	}
	if h.APID > APIDMask || h.SequenceCount > SequenceCountMask {
		return fmt.Errorf("%w: APID or sequence count out of range", ErrBadLength)
	}
	if !h.Flags.Valid() {
		return fmt.Errorf("%w: flags=%d", ErrInvalidSequenceTransition, uint8(h.Flags))
	}

	dst[0] = (h.Version&0x07)<<5 | (h.PacketType&0x01)<<4
	if h.SecondaryHeader {
		dst[0] |= 0x08
	}
	dst[0] |= byte(h.APID>>8) & 0x07
	dst[1] = byte(h.APID)
	dst[2] = byte(h.Flags)<<6 | byte(h.SequenceCount>>8)&0x3F
	dst[3] = byte(h.SequenceCount)
	dst[4] = byte(h.PacketDataLength >> 8)
	dst[5] = byte(h.PacketDataLength)
	return nil
}

// Validate applies protocol and configured length/secondary-header rules.
func (h Header) Validate(cfg Config) error {
	if h.Version != 0 {
		return protocolError("bad-version", ErrBadVersion, h,
			fmt.Sprintf("version number is %d, expected 0", h.Version))
	}

	dataSize := h.DataFieldSize()
	if dataSize < MinDataFieldSize || dataSize > cfg.MaxDataFieldSize {
		return protocolError("bad-length", ErrBadLength, h,
			fmt.Sprintf("data field size %d outside [1,%d]", dataSize, cfg.MaxDataFieldSize))
	}

	if h.SecondaryHeader {
		minimum := cfg.MinSecondaryHeaderLength
		if cfg.SecondaryHeaderMinLength != nil {
			if configured, ok := cfg.SecondaryHeaderMinLength[h.APID]; ok {
				minimum = configured
			}
		}
		if dataSize < minimum {
			return protocolError("secondary-header-length-conflict", ErrSecondaryHeaderConflict, h,
				fmt.Sprintf("secondary header requires %d data octet(s), declared data field is %d",
					minimum, dataSize))
		}
	}
	return nil
}

// Validate checks the packet's internal length consistency and header policy.
func (p *Packet) Validate(cfg Config) error {
	if p == nil {
		return ErrNilPacket
	}
	if len(p.Data) != p.Header.DataFieldSize() {
		return protocolError("length-mismatch", ErrLengthMismatch, p.Header,
			fmt.Sprintf("Go data length %d, header declares %d", len(p.Data), p.Header.DataFieldSize()))
	}
	return p.Header.Validate(cfg)
}

// MarshalBinary returns the complete wire representation.
func (p *Packet) MarshalBinary() ([]byte, error) {
	cfg, err := DefaultConfig().normalized()
	if err != nil {
		return nil, err
	}
	if err := p.Validate(cfg); err != nil {
		return nil, err
	}
	out := make([]byte, PrimaryHeaderSize+len(p.Data))
	if err := MarshalHeader(p.Header, out[:PrimaryHeaderSize]); err != nil {
		return nil, err
	}
	copy(out[PrimaryHeaderSize:], p.Data)
	return out, nil
}
