package c37118

import (
	"encoding/binary"
	"fmt"
)

const syncByte = 0xAA

const (
	headerSize   = 14 // SYNC + FRAMESIZE + IDCODE + SOC + FRACSEC
	chkSize      = 2
	minFrameSize = headerSize + chkSize
	// MaxFrameSize is the protocol maximum imposed by the 16-bit FRAMESIZE field.
	MaxFrameSize = 0xFFFF
)

// DefaultVersion is the protocol version written when Header.Version is 0.
const DefaultVersion = 2

// FrameType is the C37.118.2 frame type carried in the SYNC word.
type FrameType byte

const (
	FrameData    FrameType = 0
	FrameHeader  FrameType = 1
	FrameConfig1 FrameType = 2
	FrameConfig2 FrameType = 3
	FrameCommand FrameType = 4
	FrameConfig3 FrameType = 5
)

func (t FrameType) String() string {
	switch t {
	case FrameData:
		return "data"
	case FrameHeader:
		return "header"
	case FrameConfig1:
		return "config-1"
	case FrameConfig2:
		return "config-2"
	case FrameCommand:
		return "command"
	case FrameConfig3:
		return "config-3"
	default:
		return fmt.Sprintf("unknown(%d)", byte(t))
	}
}

// Frame is any decoded C37.118.2 frame. MarshalBinary re-encodes the frame
// to its exact wire form (decoding followed by marshaling is byte-exact).
type Frame interface {
	Type() FrameType
	MarshalBinary() ([]byte, error)
}

// Header carries the fields common to every frame: IDCODE, SOC and
// FRACSEC (split into time-quality flags and the 24-bit fraction of second).
type Header struct {
	IDCode      uint16
	SOC         uint32
	FracSec     uint32 // 24-bit fraction of second
	TimeQuality uint8
	Version     byte // protocol version 1..3; 0 selects DefaultVersion on encode
}

func (h *Header) version() byte {
	if h.Version == 0 {
		return DefaultVersion
	}
	return h.Version
}

// parseSync validates the second SYNC byte: reserved bit clear, known frame
// type, supported protocol version.
func parseSync(b byte) (FrameType, byte, bool) {
	if b&0x80 != 0 {
		return 0, 0, false
	}
	ft := FrameType((b >> 4) & 0x07)
	if ft > FrameConfig3 {
		return 0, 0, false
	}
	ver := b & 0x0F
	if ver < 1 || ver > 3 {
		return 0, 0, false
	}
	return ft, ver, true
}

// marshalFrame assembles SYNC..CHK around an already encoded body.
func marshalFrame(t FrameType, h *Header, body []byte) ([]byte, error) {
	size := headerSize + len(body) + chkSize
	if size > MaxFrameSize {
		return nil, ErrFrameTooLarge
	}
	out := make([]byte, size)
	out[0] = syncByte
	out[1] = byte(t)<<4 | h.version()
	binary.BigEndian.PutUint16(out[2:4], uint16(size))
	binary.BigEndian.PutUint16(out[4:6], h.IDCode)
	binary.BigEndian.PutUint32(out[6:10], h.SOC)
	binary.BigEndian.PutUint32(out[10:14], uint32(h.TimeQuality)<<24|h.FracSec&0x00FFFFFF)
	copy(out[headerSize:], body)
	binary.BigEndian.PutUint16(out[size-chkSize:], crcCCITT(out[:size-chkSize]))
	return out, nil
}

// parseFrame validates and decodes one complete, CRC-checked frame.
// raw must include SYNC through CHK. cfg may be nil (data frames then keep
// their raw payload).
func parseFrame(ft FrameType, ver byte, raw []byte, cfg *ConfigFrame) (Frame, error) {
	h := Header{
		IDCode:      binary.BigEndian.Uint16(raw[4:6]),
		SOC:         binary.BigEndian.Uint32(raw[6:10]),
		TimeQuality: raw[10],
		FracSec:     binary.BigEndian.Uint32(raw[10:14]) & 0x00FFFFFF,
		Version:     ver,
	}
	body := raw[headerSize : len(raw)-chkSize]
	switch ft {
	case FrameData:
		return decodeDataFrame(h, body, cfg)
	case FrameHeader:
		return &HeaderFrame{Header: h, Data: append([]byte(nil), body...)}, nil
	case FrameConfig1, FrameConfig2:
		return decodeConfigFrame(h, ft, body)
	case FrameCommand:
		return decodeCommandFrame(h, body)
	default:
		return nil, fmt.Errorf("%w: %s frames are not decoded", ErrUnsupported, ft)
	}
}
