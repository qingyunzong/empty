package ospfv3

import "encoding/binary"

// Header is the fixed 16-byte OSPFv3 packet header.
type Header struct {
	Version      uint8
	Type         PacketType
	PacketLength uint16
	RouterID     uint32
	AreaID       uint32
	Checksum     uint16
	InstanceID   uint8
	Reserved     uint8
}

// DecodeHeader parses the fixed packet header. PacketLength is checked
// for a sane lower bound but the caller is responsible for checking
// whether the length agrees with the complete message.
func DecodeHeader(b []byte) (Header, error) {
	if len(b) < HeaderLen {
		return Header{}, at("header", len(b), ErrShortBuffer)
	}
	h := Header{
		Version:      b[0],
		Type:         PacketType(b[1]),
		PacketLength: binary.BigEndian.Uint16(b[2:4]),
		RouterID:     binary.BigEndian.Uint32(b[4:8]),
		AreaID:       binary.BigEndian.Uint32(b[8:12]),
		Checksum:     binary.BigEndian.Uint16(b[12:14]),
		InstanceID:   b[14],
		Reserved:     b[15],
	}
	if err := h.validate(); err != nil {
		return Header{}, err
	}
	return h, nil
}

func (h Header) validate() error {
	if h.Version != Version {
		return at("version", 0, ErrVersion)
	}
	if !h.Type.valid() {
		return at("type", 1, ErrPacketType)
	}
	if h.PacketLength < HeaderLen {
		return at("packet length", 2, ErrPacketLength)
	}
	if h.Reserved != 0 {
		return at("reserved", 15, ErrReserved)
	}
	return nil
}

// MarshalTo writes the header into dst. The checksum and packet length
// are written verbatim; use Packet.MarshalTo to have them computed.
func (h Header) MarshalTo(dst []byte) (int, error) {
	if len(dst) < HeaderLen {
		return 0, at("header", len(dst), ErrBufferTooSmall)
	}
	if h.Version != Version {
		return 0, at("version", 0, ErrVersion)
	}
	if !h.Type.valid() {
		return 0, at("type", 1, ErrPacketType)
	}
	if h.PacketLength < HeaderLen {
		return 0, at("packet length", 2, ErrPacketLength)
	}
	if h.Reserved != 0 {
		return 0, at("reserved", 15, ErrReserved)
	}
	dst[0] = h.Version
	dst[1] = byte(h.Type)
	binary.BigEndian.PutUint16(dst[2:4], h.PacketLength)
	binary.BigEndian.PutUint32(dst[4:8], h.RouterID)
	binary.BigEndian.PutUint32(dst[8:12], h.AreaID)
	binary.BigEndian.PutUint16(dst[12:14], h.Checksum)
	dst[14] = h.InstanceID
	dst[15] = h.Reserved
	return HeaderLen, nil
}

// MarshalBinary implements encoding.BinaryMarshaler.
func (h Header) MarshalBinary() ([]byte, error) {
	b := make([]byte, HeaderLen)
	_, err := h.MarshalTo(b)
	return b, err
}

// UnmarshalBinary implements encoding.BinaryUnmarshaler.
func (h *Header) UnmarshalBinary(b []byte) error {
	v, err := DecodeHeader(b)
	if err != nil {
		return err
	}
	*h = v
	return nil
}
