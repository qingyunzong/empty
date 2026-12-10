package c37118

import (
	"errors"
	"fmt"
)

var (
	// ErrNeedMoreData is returned by Decoder.Next when the buffered bytes
	// do not yet contain a complete frame. It is not a stream error.
	ErrNeedMoreData = errors.New("c37118: incomplete frame, more input required")

	// ErrBufferFull is returned by Decoder.Write when accepting the bytes
	// would exceed the configured buffer limit. Drain frames with Next
	// before writing more.
	ErrBufferFull = errors.New("c37118: decoder buffer limit reached, drain frames with Next before writing more")

	// ErrChannelConflict reports a mismatch between declared channel
	// counts (or extended lengths) and the actual payload size.
	ErrChannelConflict = errors.New("c37118: declared channel layout conflicts with payload size")

	// ErrUnsupported reports a syntactically valid frame this package
	// does not decode (e.g. configuration frame 3).
	ErrUnsupported = errors.New("c37118: unsupported frame")

	// ErrFrameTooLarge reports an encoding attempt that would exceed the
	// 16-bit FRAMESIZE domain.
	ErrFrameTooLarge = errors.New("c37118: encoded frame exceeds 65535 bytes")
)

// Reason classifies why a Decoder rejected input bytes.
type Reason uint8

const (
	ReasonUnknown Reason = iota
	// ReasonGarbage: bytes that are not part of any frame candidate.
	ReasonGarbage
	// ReasonBadSync: 0xAA not followed by a valid frame type / version nibble.
	ReasonBadSync
	// ReasonBadSize: FRAMESIZE below the minimum header+CHK size or above
	// the configured maximum frame size.
	ReasonBadSize
	// ReasonBadCRC: CRC-CCITT check failed for a frame candidate.
	ReasonBadCRC
	// ReasonBadPayload: CRC valid but the body violates the frame layout
	// (e.g. channel declarations conflicting with payload size).
	ReasonBadPayload
	// ReasonTruncated: stream ended with a partial frame candidate buffered.
	ReasonTruncated
)

func (r Reason) String() string {
	switch r {
	case ReasonGarbage:
		return "garbage bytes"
	case ReasonBadSync:
		return "invalid sync word or version"
	case ReasonBadSize:
		return "frame size out of bounds"
	case ReasonBadCRC:
		return "CRC-CCITT check failed"
	case ReasonBadPayload:
		return "invalid frame payload"
	case ReasonTruncated:
		return "truncated trailing input"
	default:
		return "unknown"
	}
}

// RejectError reports input bytes the Decoder discarded. Offset is the
// absolute stream offset of the first discarded byte and Length the number
// of discarded bytes. Rejections depend only on the byte stream, never on
// how the stream was chunked into Write calls.
type RejectError struct {
	Offset uint64
	Length uint64
	Reason Reason
	Detail string
}

func (e *RejectError) Error() string {
	if e.Detail != "" {
		return fmt.Sprintf("c37118: rejected %d byte(s) at offset %d: %s: %s",
			e.Length, e.Offset, e.Reason, e.Detail)
	}
	return fmt.Sprintf("c37118: rejected %d byte(s) at offset %d: %s",
		e.Length, e.Offset, e.Reason)
}
