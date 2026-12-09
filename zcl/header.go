package zcl

import "fmt"

// Frame control field bit masks (ZCL 7, section 2.1.1).
const (
	fcFrameTypeMask   = 0x03
	fcManufacturerBit = 0x04
	fcDirectionBit    = 0x08
	fcDefaultRspBit   = 0x10
	fcReservedMask    = 0xe0
)

// Frame type values carried in the low two bits of the frame control field.
const (
	FrameTypeProfile   = 0
	FrameTypeCluster   = 1
	FrameTypeReserved2 = 2
	FrameTypeReserved3 = 3
)

// Direction values for the frame control direction bit.
const (
	DirectionClientToServer = 0
	DirectionServerToClient = 1
)

// FrameControl is the one-byte ZCL frame control field, exposed as a typed
// value so callers can inspect individual flags without bit arithmetic.
type FrameControl uint8

// FrameType returns the low two bits.
func (f FrameControl) FrameType() uint8 { return uint8(f) & fcFrameTypeMask }

// ManufacturerSpecific reports whether the manufacturer-specific bit is set.
func (f FrameControl) ManufacturerSpecific() bool { return f&fcManufacturerBit != 0 }

// Direction returns the direction bit.
func (f FrameControl) Direction() uint8 {
	if f&fcDirectionBit != 0 {
		return DirectionServerToClient
	}
	return DirectionClientToServer
}

// DisableDefaultResponse reports whether default response suppression is set.
func (f FrameControl) DisableDefaultResponse() bool { return f&fcDefaultRspBit != 0 }

// Header is a decoded ZCL frame header. The header is 3 bytes for a generic
// (non-manufacturer) frame and 5 bytes when FrameControl carries the
// manufacturer-specific bit, in which case ManufacturerCode is present.
type Header struct {
	FrameControl     FrameControl
	ManufacturerCode uint16
	SequenceNumber   uint8
	CommandID        uint8
}

// NewFrameControl packs the individual flags into a frame control byte. It
// validates the frame type but does not enforce the reserved-bit rule here;
// callers should simply leave reserved bits zero.
func NewFrameControl(frameType uint8, manufacturerSpecific bool,
	direction uint8, disableDefaultResponse bool) (FrameControl, error) {
	if frameType > FrameTypeCluster {
		return 0, fmt.Errorf("%w: %d", ErrFrameType, frameType)
	}
	if direction > DirectionServerToClient {
		return 0, fmt.Errorf("%w: direction %d", ErrFrameType, direction)
	}
	var fc FrameControl
	fc |= FrameControl(frameType & fcFrameTypeMask)
	if manufacturerSpecific {
		fc |= fcManufacturerBit
	}
	if direction == DirectionServerToClient {
		fc |= fcDirectionBit
	}
	if disableDefaultResponse {
		fc |= fcDefaultRspBit
	}
	return fc, nil
}

// DecodeHeader decodes a ZCL header from the head of buf and returns it with
// the number of bytes consumed. A manufacturer-specific frame requires the two
// manufacturer-code bytes; otherwise the header is exactly three bytes.
func DecodeHeader(buf []byte) (Header, int, error) {
	r := NewReader(buf)
	fcByte, err := r.ReadUint8()
	if err != nil {
		return Header{}, 0, err
	}
	fc := FrameControl(fcByte)
	if fc&fcReservedMask != 0 {
		return Header{}, 0, fmt.Errorf("%w: frame control 0x%02x", ErrReserved, fcByte)
	}
	if ft := fc.FrameType(); ft > FrameTypeCluster {
		return Header{}, 0, fmt.Errorf("%w: %d", ErrFrameType, ft)
	}

	h := Header{FrameControl: fc}
	if fc.ManufacturerSpecific() {
		code, err := r.ReadUint16()
		if err != nil {
			return Header{}, 0, ErrTruncated
		}
		h.ManufacturerCode = code
	}
	seq, err := r.ReadUint8()
	if err != nil {
		return Header{}, 0, ErrTruncated
	}
	h.SequenceNumber = seq
	cmd, err := r.ReadUint8()
	if err != nil {
		return Header{}, 0, ErrTruncated
	}
	h.CommandID = cmd
	return h, r.Pos(), nil
}

// EncodeHeader serializes h and returns the exact 3- or 5-byte slice. It
// enforces consistency between the manufacturer-specific bit and the code.
func EncodeHeader(h Header) ([]byte, error) {
	fc := h.FrameControl
	if fc&fcReservedMask != 0 {
		return nil, fmt.Errorf("%w: frame control 0x%02x", ErrReserved, uint8(fc))
	}
	if ft := fc.FrameType(); ft > FrameTypeCluster {
		return nil, fmt.Errorf("%w: %d", ErrFrameType, ft)
	}
	switch {
	case fc.ManufacturerSpecific() && h.ManufacturerCode == 0:
		// Code 0x0000 is reserved and cannot identify a manufacturer.
		return nil, fmt.Errorf("%w: specific bit set but code is zero", ErrManufacturer)
	case !fc.ManufacturerSpecific() && h.ManufacturerCode != 0:
		return nil, fmt.Errorf("%w: code 0x%04x without specific bit",
			ErrManufacturer, h.ManufacturerCode)
	}
	size := 3
	if fc.ManufacturerSpecific() {
		size = 5
	}
	w := NewWriter(size)
	w.WriteUint8(uint8(fc))
	if fc.ManufacturerSpecific() {
		w.WriteUint16(h.ManufacturerCode)
	}
	w.WriteUint8(h.SequenceNumber)
	w.WriteUint8(h.CommandID)
	return w.Bytes(), nil
}

// HeaderLen returns the on-wire header length implied by the frame control
// flags: 5 bytes for a manufacturer-specific frame, 3 otherwise.
func HeaderLen(fc FrameControl) int {
	if fc.ManufacturerSpecific() {
		return 5
	}
	return 3
}
