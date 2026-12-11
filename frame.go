package cyphal

import (
	"encoding/binary"
	"errors"
	"fmt"
)

const (
	// MaxCANID is the largest valid 29-bit extended CAN identifier.
	MaxCANID uint32 = 0x1FFFFFFF

	// MaxFrameData is the largest Cyphal/CAN frame data field (CAN FD).
	MaxFrameData = 64

	// StreamHeaderSize is the size of the canonical byte-stream frame header:
	// four bytes of little-endian CAN ID followed by one DLC byte.
	StreamHeaderSize = 5
)

// Frame is one Cyphal/CAN transport frame. Data includes the final tail byte.
// The slice may alias the caller's storage.
type Frame struct {
	CANID uint32
	Data  []byte
}

// Validate checks the transport-independent frame envelope.
func (f Frame) Validate(maxFrameData int) error {
	if f.CANID > MaxCANID {
		return fmt.Errorf("%w: %#x", ErrInvalidCANID, f.CANID)
	}
	if len(f.Data) == 0 {
		return ErrEmptyFrame
	}
	if maxFrameData <= 0 {
		maxFrameData = MaxFrameData
	}
	if maxFrameData > MaxFrameData {
		return fmt.Errorf("%w: maximum %d exceeds %d", ErrInvalidOptions, maxFrameData, MaxFrameData)
	}
	if len(f.Data) > maxFrameData {
		return fmt.Errorf("%w: %d > %d", ErrFrameTooLarge, len(f.Data), maxFrameData)
	}
	return nil
}

// SessionKey removes the three priority bits from a CAN ID. Transfer-ID
// sequence spaces are scoped by the remaining session-defining identifier
// bits, so priority changes cannot mix transfers.
func SessionKey(canID uint32) uint32 {
	return canID & 0x03FFFFFF
}

// AppendFrame appends one frame in the package's canonical byte-stream format:
//
//	little-endian uint32 CAN ID | one DLC byte | DLC data bytes
//
// The DLC must be in [1, 64].
func AppendFrame(dst []byte, f Frame) ([]byte, error) {
	if err := f.Validate(MaxFrameData); err != nil {
		return dst, err
	}
	var hdr [StreamHeaderSize]byte
	binary.LittleEndian.PutUint32(hdr[:4], f.CANID)
	hdr[4] = byte(len(f.Data))
	dst = append(dst, hdr[:]...)
	dst = append(dst, f.Data...)
	return dst, nil
}

// ReadFrame parses one frame from the canonical byte-stream format and returns
// the number of bytes consumed. The returned Data aliases src.
func ReadFrame(src []byte) (Frame, int, error) {
	if len(src) < StreamHeaderSize {
		return Frame{}, 0, ErrStreamTruncated
	}
	canID := binary.LittleEndian.Uint32(src[:4])
	if canID > MaxCANID {
		return Frame{}, 0, fmt.Errorf("%w: CAN ID %#x", ErrInvalidCANID, canID)
	}
	dlc := int(src[4])
	if dlc < 1 || dlc > MaxFrameData {
		return Frame{}, 0, fmt.Errorf("%w: DLC %d", ErrStreamInvalid, dlc)
	}
	total := StreamHeaderSize + dlc
	if len(src) < total {
		return Frame{}, 0, ErrStreamTruncated
	}
	return Frame{CANID: canID, Data: src[StreamHeaderSize:total]}, total, nil
}

// ReadFrames parses all complete frames in src. It fails if a trailing partial
// frame is present. Returned Data slices alias src.
func ReadFrames(src []byte) ([]Frame, error) {
	frames := make([]Frame, 0, len(src)/StreamHeaderSize)
	for len(src) > 0 {
		f, n, err := ReadFrame(src)
		if err != nil {
			return nil, err
		}
		frames = append(frames, f)
		src = src[n:]
	}
	return frames, nil
}

var (
	ErrInvalidCANID    = errors.New("cyphal: invalid CAN ID")
	ErrEmptyFrame      = errors.New("cyphal: empty frame")
	ErrFrameTooLarge   = errors.New("cyphal: frame data exceeds limit")
	ErrInvalidTailByte = errors.New("cyphal: invalid tail byte")
	ErrStreamTruncated = errors.New("cyphal: truncated stream")
	ErrStreamInvalid   = errors.New("cyphal: invalid stream frame")
)
