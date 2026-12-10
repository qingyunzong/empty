package rsocket

import (
	"errors"
	"fmt"
)

var (
	// ErrShortHeader is returned when an RSocket frame has fewer than six header bytes.
	ErrShortHeader = errors.New("rsocket: frame is shorter than the 6-byte header")
	// ErrInvalidFrameLength is returned when a TCP 24-bit length is below the RSocket header size.
	ErrInvalidFrameLength = errors.New("rsocket: invalid 24-bit frame length")
	// ErrReservedStreamID is returned when the reserved high bit of a stream ID is set.
	ErrReservedStreamID = errors.New("rsocket: reserved stream-ID high bit is set")
	// ErrInvalidStreamID is returned when a stream ID violates a frame-type constraint.
	ErrInvalidStreamID = errors.New("rsocket: stream ID conflicts with frame type")
	// ErrReservedFrameType is returned for the reserved frame type zero.
	ErrReservedFrameType = errors.New("rsocket: reserved frame type 0x00")
	// ErrInvalidFrameType is returned for a frame type outside the 6-bit wire field.
	ErrInvalidFrameType = errors.New("rsocket: frame type is outside the 6-bit field")
	// ErrInvalidFlags is returned when flag bits outside the 10-bit field are used.
	ErrInvalidFlags = errors.New("rsocket: flags are outside the 10-bit field")
	// ErrMetadataLength is returned when a metadata length cannot fit in the frame.
	ErrMetadataLength = errors.New("rsocket: metadata length is out of bounds")
	// ErrInvalidDemand is returned for a zero or out-of-range Reactive Streams demand.
	ErrInvalidDemand = errors.New("rsocket: request demand must be between 1 and 2147483647")
	// ErrInvalidFrameBody is returned when a type-specific body is truncated or has trailing bytes.
	ErrInvalidFrameBody = errors.New("rsocket: invalid frame body")
	// ErrFrameTooLarge is returned when a declared frame exceeds the decoder configuration.
	ErrFrameTooLarge = errors.New("rsocket: frame exceeds configured maximum")
	// ErrFragmentBudget is returned when reassembly exceeds byte or fragment limits.
	ErrFragmentBudget = errors.New("rsocket: fragmented message exceeds reassembly budget")
	// ErrFragmentSequence is returned for an invalid fragment transition.
	ErrFragmentSequence = errors.New("rsocket: invalid fragment sequence")
	// ErrFragmentUnclosed is returned when a stream still has an incomplete fragment sequence.
	ErrFragmentUnclosed = errors.New("rsocket: unfinished fragment sequence")
	// ErrTruncated is returned at end of input while a TCP frame is incomplete.
	ErrTruncated = errors.New("rsocket: truncated TCP frame")
	// ErrDecoderFailed is returned after a decoder has encountered a fatal protocol error.
	ErrDecoderFailed = errors.New("rsocket: decoder is in failed state")
	// ErrInvalidFragmentSize is returned when a fragment limit cannot contain a frame header.
	ErrInvalidFragmentSize = errors.New("rsocket: fragment size is too small")
)

// ProtocolError identifies a deterministic failure in a byte stream. Offset is the
// absolute byte offset of the offending TCP length-prefixed frame.
type ProtocolError struct {
	Offset int64
	Reason error
}

func (e *ProtocolError) Error() string {
	if e.Offset >= 0 {
		return fmt.Sprintf("rsocket: protocol error at offset %d: %v", e.Offset, e.Reason)
	}
	return fmt.Sprintf("rsocket: protocol error: %v", e.Reason)
}

// Unwrap exposes the underlying sentinel error for errors.Is and errors.As.
func (e *ProtocolError) Unwrap() error { return e.Reason }

// FragmentError identifies a reassembly failure for one stream.
type FragmentError struct {
	StreamID uint32
	Reason   error
}

func (e *FragmentError) Error() string {
	return fmt.Sprintf("rsocket: fragment error on stream %d: %v", e.StreamID, e.Reason)
}

// Unwrap exposes the underlying sentinel error.
func (e *FragmentError) Unwrap() error { return e.Reason }
