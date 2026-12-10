package modbustcp

import (
	"encoding/binary"
	"errors"
	"sync"
)

const (
	MBAPHeaderLength = 7
	MinADULength     = MBAPHeaderLength + 1
	MaxADULength     = 261
	PDUMaxLength     = 253
)

var (
	ErrProtocolID  = errors.New("modbus tcp: MBAP protocol identifier must be zero")
	ErrLengthRange = errors.New("modbus tcp: MBAP length must be between 2 and 255")
	ErrTruncated   = errors.New("modbus tcp: truncated ADU")
	ErrFrameLength = errors.New("modbus tcp: invalid ADU length")
)

type MBAPHeader struct {
	TransactionID uint16
	ProtocolID    uint16
	Length        uint16
	UnitID        uint8
}

type ADU struct {
	TransactionID uint16
	UnitID        uint8
	PDU           [PDUMaxLength]byte
	PDULength     int
}

func (a ADU) FunctionCode() uint8 {
	if a.PDULength == 0 {
		return 0
	}
	return a.PDU[0]
}

func (a ADU) PDUBytes() []byte {
	if a.PDULength <= 0 {
		return nil
	}
	return a.PDU[:a.PDULength]
}

func (a ADU) Marshal() ([]byte, error) {
	return a.MarshalAppend(nil)
}

func (a ADU) MarshalAppend(dst []byte) ([]byte, error) {
	if a.PDULength < 1 || a.PDULength > PDUMaxLength {
		return nil, ErrFrameLength
	}

	start := len(dst)
	dst = append(dst, make([]byte, MBAPHeaderLength+a.PDULength)...)
	binary.BigEndian.PutUint16(dst[start:], a.TransactionID)
	binary.BigEndian.PutUint16(dst[start+2:], 0)
	binary.BigEndian.PutUint16(dst[start+4:], uint16(a.PDULength+1))
	dst[start+6] = a.UnitID
	copy(dst[start+7:], a.PDU[:a.PDULength])
	return dst, nil
}

func ParseMBAPHeader(b []byte) (MBAPHeader, error) {
	if len(b) < MBAPHeaderLength {
		return MBAPHeader{}, ErrTruncated
	}

	header := MBAPHeader{
		TransactionID: binary.BigEndian.Uint16(b),
		ProtocolID:    binary.BigEndian.Uint16(b[2:]),
		Length:        binary.BigEndian.Uint16(b[4:]),
		UnitID:        b[6],
	}
	if header.ProtocolID != 0 {
		return MBAPHeader{}, ErrProtocolID
	}
	if header.Length > PDUMaxLength+2 {
		return MBAPHeader{}, ErrLengthRange
	}
	if header.Length < 2 {
		return MBAPHeader{}, ErrLengthRange
	}
	return header, nil
}

func ParseADU(b []byte) (ADU, error) {
	header, err := ParseMBAPHeader(b)
	if err != nil {
		return ADU{}, err
	}

	frameLength := int(header.Length) + 6
	if len(b) < frameLength {
		return ADU{}, ErrTruncated
	}
	if frameLength < MinADULength || frameLength > MaxADULength {
		return ADU{}, ErrFrameLength
	}

	pduLength := int(header.Length) - 1
	if pduLength < 1 || pduLength > PDUMaxLength {
		return ADU{}, ErrFrameLength
	}

	adu := ADU{
		TransactionID: header.TransactionID,
		UnitID:        header.UnitID,
		PDULength:     pduLength,
	}
	copy(adu.PDU[:], b[7:frameLength])
	return adu, nil
}

func MarshalADU(transactionID uint16, unitID uint8, pdu []byte) ([]byte, error) {
	if len(pdu) < 1 || len(pdu) > PDUMaxLength {
		return nil, ErrFrameLength
	}

	adu := ADU{TransactionID: transactionID, UnitID: unitID, PDULength: len(pdu)}
	copy(adu.PDU[:], pdu)
	return adu.Marshal()
}

// SplitADU separates one Modbus TCP ADU from a byte stream. A nil ADU with a
// nil error means that more bytes are required.
func SplitADU(data []byte) (adu []byte, rest []byte, err error) {
	if len(data) < MBAPHeaderLength {
		return nil, data, nil
	}

	header, err := ParseMBAPHeader(data)
	if err != nil {
		return nil, data, err
	}

	frameLength := int(header.Length) + 6
	if frameLength < MinADULength || frameLength > MaxADULength {
		return nil, data, ErrFrameLength
	}
	if len(data) < frameLength {
		return nil, data, nil
	}
	return data[:frameLength], data[frameLength:], nil
}

// ScanADU is a bufio.SplitFunc for Modbus TCP streams.
func ScanADU(data []byte, atEOF bool) (advance int, token []byte, err error) {
	adu, rest, err := SplitADU(data)
	if err != nil {
		return 0, nil, err
	}
	if adu != nil {
		return len(data) - len(rest), adu, nil
	}
	if atEOF && len(data) > 0 {
		return len(data), nil, ErrTruncated
	}
	return 0, nil, nil
}

// Framer incrementally parses a TCP byte stream. It is safe for concurrent use.
type Framer struct {
	mu  sync.Mutex
	buf []byte
	err error
}

func NewFramer() *Framer {
	return &Framer{buf: make([]byte, 0, MaxADULength)}
}

func (f *Framer) Feed(in []byte) ([]ADU, error) {
	f.mu.Lock()
	defer f.mu.Unlock()

	if f.err != nil {
		return nil, f.err
	}
	if len(in) > 0 {
		f.buf = append(f.buf, in...)
	}

	var frames []ADU
	for {
		raw, rest, err := SplitADU(f.buf)
		if err != nil {
			f.err = err
			return frames, err
		}
		if raw == nil {
			f.buf = rest
			return frames, nil
		}

		adu, err := ParseADU(raw)
		if err != nil {
			f.err = err
			return frames, err
		}
		frames = append(frames, adu)
		f.buf = rest
	}
}

func (f *Framer) Reset() {
	f.mu.Lock()
	f.buf = f.buf[:0]
	f.err = nil
	f.mu.Unlock()
}

func (f *Framer) Err() error {
	f.mu.Lock()
	defer f.mu.Unlock()
	return f.err
}
