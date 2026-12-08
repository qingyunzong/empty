package ospfv3

import "encoding/binary"

// LSAHeader is the fixed 20-byte OSPFv3 LSA header.
type LSAHeader struct {
	Age               uint16
	Type              LSAType
	LinkStateID       uint32
	AdvertisingRouter uint32
	SequenceNumber    uint32
	Checksum          uint16
	Length            uint16
}

// AgeSeconds returns the LS age with the DoNotAge flag removed.
func (h LSAHeader) AgeSeconds() uint16 { return h.Age & 0x7fff }

// DoNotAge reports whether the DoNotAge bit is set in the LS age field.
func (h LSAHeader) DoNotAge() bool { return h.Age&0x8000 != 0 }

// DecodeLSAHeader parses a 20-byte LSA header. It is safe to call with a
// larger buffer; only the first 20 bytes are read. The LSA checksum cannot
// be verified without the LSA body.
func DecodeLSAHeader(b []byte) (LSAHeader, error) {
	if len(b) < LSAHeaderLen {
		return LSAHeader{}, at("lsa header", len(b), ErrShortBuffer)
	}
	h := LSAHeader{
		Age:               binary.BigEndian.Uint16(b[0:2]),
		Type:              LSAType(binary.BigEndian.Uint16(b[2:4])),
		LinkStateID:       binary.BigEndian.Uint32(b[4:8]),
		AdvertisingRouter: binary.BigEndian.Uint32(b[8:12]),
		SequenceNumber:    binary.BigEndian.Uint32(b[12:16]),
		Checksum:          binary.BigEndian.Uint16(b[16:18]),
		Length:            binary.BigEndian.Uint16(b[18:20]),
	}
	if err := h.Validate(); err != nil {
		return LSAHeader{}, err
	}
	return h, nil
}

// Validate checks the header fields that can be validated without the
// LSA body. The checksum is not checked here.
func (h LSAHeader) Validate() error {
	if h.AgeSeconds() > MaxAge {
		return at("ls age", 0, ErrAge)
	}
	if !h.Type.valid() {
		return at("ls type", 2, ErrLSAType)
	}
	if h.Length < LSAHeaderLen {
		return at("lsa length", 18, ErrLSALength)
	}
	return nil
}

// MarshalTo writes a raw LSA header to dst. Length and Checksum are written
// verbatim; LSA.MarshalTo derives and validates them.
func (h LSAHeader) MarshalTo(dst []byte) (int, error) {
	if len(dst) < LSAHeaderLen {
		return 0, at("lsa header", len(dst), ErrBufferTooSmall)
	}
	if err := h.Validate(); err != nil {
		return 0, err
	}
	binary.BigEndian.PutUint16(dst[0:2], h.Age)
	binary.BigEndian.PutUint16(dst[2:4], uint16(h.Type))
	binary.BigEndian.PutUint32(dst[4:8], h.LinkStateID)
	binary.BigEndian.PutUint32(dst[8:12], h.AdvertisingRouter)
	binary.BigEndian.PutUint32(dst[12:16], h.SequenceNumber)
	binary.BigEndian.PutUint16(dst[16:18], h.Checksum)
	binary.BigEndian.PutUint16(dst[18:20], h.Length)
	return LSAHeaderLen, nil
}

// MarshalBinary implements encoding.BinaryMarshaler.
func (h LSAHeader) MarshalBinary() ([]byte, error) {
	b := make([]byte, LSAHeaderLen)
	_, err := h.MarshalTo(b)
	return b, err
}

// UnmarshalBinary implements encoding.BinaryUnmarshaler.
func (h *LSAHeader) UnmarshalBinary(b []byte) error {
	v, err := DecodeLSAHeader(b)
	if err != nil {
		return err
	}
	*h = v
	return nil
}
