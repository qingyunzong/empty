package cyphal

import "fmt"

// Encoder fragments application payloads into Cyphal/CAN transport frames.
// The zero value uses Classic CAN (8-byte data field) and a trailing CRC.
type Encoder struct {
	MaxFrameData int
	Layout       CRCLayout
}

// NewEncoder validates maxFrameData. Pass 0 for the Classic CAN MTU of 8.
func NewEncoder(maxFrameData int) (*Encoder, error) {
	if maxFrameData == 0 {
		maxFrameData = 8
	}
	if maxFrameData < 2 || maxFrameData > MaxFrameData {
		return nil, fmt.Errorf("%w: MaxFrameData must be in [2, %d]", ErrInvalidOptions, MaxFrameData)
	}
	return &Encoder{MaxFrameData: maxFrameData, Layout: CRCTrailer}, nil
}

// EncodeTransfer is a convenience wrapper around Encoder.Encode.
func EncodeTransfer(canID uint32, transferID uint8, payload []byte, maxFrameData int) ([]Frame, error) {
	e, err := NewEncoder(maxFrameData)
	if err != nil {
		return nil, err
	}
	return e.Encode(canID, transferID, payload)
}

// Encode fragments payload. Up to MaxFrameData-1 application bytes fit in a
// single frame. Larger payloads are encoded as a multi-frame transfer with the
// transfer CRC and alternating toggle bit.
func (e Encoder) Encode(canID uint32, transferID uint8, payload []byte) ([]Frame, error) {
	maxFrameData := e.MaxFrameData
	if maxFrameData == 0 {
		maxFrameData = 8
	}
	if maxFrameData < 2 || maxFrameData > MaxFrameData {
		return nil, fmt.Errorf("%w: MaxFrameData must be in [2, %d]", ErrInvalidOptions, MaxFrameData)
	}
	if canID > MaxCANID {
		return nil, fmt.Errorf("%w: %#x", ErrInvalidCANID, canID)
	}
	if transferID > MaxTransferID {
		return nil, fmt.Errorf("%w: transfer ID %d", ErrInvalidTailByte, transferID)
	}
	layout := e.Layout
	if layout == CRCAuto {
		layout = CRCTrailer
	}
	if layout != CRCTrailer && layout != CRCPrefix {
		return nil, fmt.Errorf("%w: unknown CRC layout %d", ErrInvalidOptions, layout)
	}

	maxPayload := maxFrameData - 1
	if len(payload) <= maxPayload {
		tail, err := MakeTailByte(true, true, false, transferID)
		if err != nil {
			return nil, err
		}
		data := make([]byte, len(payload)+1)
		copy(data, payload)
		data[len(payload)] = byte(tail)
		return []Frame{{CANID: canID, Data: data}}, nil
	}

	wireLen := len(payload) + 2
	wire := make([]byte, wireLen)
	crc := CRC16CCITTFalse(payload)
	switch layout {
	case CRCTrailer:
		copy(wire, payload)
		wire[wireLen-2] = byte(crc)
		wire[wireLen-1] = byte(crc >> 8)
	case CRCPrefix:
		wire[0] = byte(crc)
		wire[1] = byte(crc >> 8)
		copy(wire[2:], payload)
	}

	frameCount := (wireLen + maxPayload - 1) / maxPayload
	frames := make([]Frame, frameCount)
	offset := 0
	for i := 0; i < frameCount; i++ {
		n := wireLen - offset
		if n > maxPayload {
			n = maxPayload
		}
		tail, err := MakeTailByte(i == 0, i == frameCount-1, i&1 != 0, transferID)
		if err != nil {
			return nil, err
		}
		data := make([]byte, n+1)
		copy(data, wire[offset:offset+n])
		data[n] = byte(tail)
		frames[i] = Frame{CANID: canID, Data: data}
		offset += n
	}
	return frames, nil
}
