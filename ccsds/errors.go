package ccsds

import (
	"errors"
	"fmt"
)

var (
	// ErrNilPacket is returned when a nil packet is supplied.
	ErrNilPacket = errors.New("ccsds: nil packet")

	// ErrShortHeader means fewer than six primary-header octets are available.
	ErrShortHeader = errors.New("ccsds: short primary header")

	// ErrBadVersion means the 3-bit version number is not zero.
	ErrBadVersion = errors.New("ccsds: unsupported Space Packet version")

	// ErrBadLength means a declared length violates a configured boundary.
	ErrBadLength = errors.New("ccsds: invalid packet data length")

	// ErrLengthMismatch means a Go Packet's data length differs from its header.
	ErrLengthMismatch = errors.New("ccsds: packet data length does not match header")

	// ErrSecondaryHeaderConflict means the secondary-header flag is set but the
	// declared data field is shorter than the configured secondary header.
	ErrSecondaryHeaderConflict = errors.New("ccsds: secondary header flag conflicts with declared length")

	// ErrTruncated means a frame ended before its declared bytes were read.
	ErrTruncated = errors.New("ccsds: truncated Space Packet")

	// ErrInvalidSequenceTransition is returned by the segmentation state machine.
	ErrInvalidSequenceTransition = errors.New("ccsds: illegal sequence flag transition")

	// ErrInconsistentSegmentHeader means immutable header fields differ between segments.
	ErrInconsistentSegmentHeader = errors.New("ccsds: inconsistent segmented packet header")

	// ErrSequenceGap means one or more 14-bit sequence counts were skipped.
	ErrSequenceGap = errors.New("ccsds: missing packet sequence count")

	// ErrDuplicateSequence means the same APID sequence count was repeated.
	ErrDuplicateSequence = errors.New("ccsds: duplicate packet sequence count")

	// ErrReassemblyLimit means a configured segment or memory bound was reached.
	ErrReassemblyLimit = errors.New("ccsds: reassembly memory or segment limit exceeded")

	// ErrInvalidConfig means an option is outside its supported range.
	ErrInvalidConfig = errors.New("ccsds: invalid configuration")
)

// ProtocolError identifies a rejected wire or reassembly record.
type ProtocolError struct {
	Code          string
	APID          uint16
	SequenceCount uint16
	Detail        string
	Cause         error
}

func (e *ProtocolError) Error() string {
	message := "ccsds: " + e.Code
	if e.APID != 0 || e.SequenceCount != 0 {
		message += fmt.Sprintf(" (apid=%d sequence=%d)", e.APID, e.SequenceCount)
	}
	if e.Detail != "" {
		message += ": " + e.Detail
	}
	if e.Cause != nil {
		message += ": " + e.Cause.Error()
	}
	return message
}

// Unwrap exposes the sentinel error for errors.Is.
func (e *ProtocolError) Unwrap() error {
	return e.Cause
}

func protocolError(code string, cause error, header Header, detail string) *ProtocolError {
	return &ProtocolError{
		Code:          code,
		APID:          header.APID,
		SequenceCount: header.SequenceCount,
		Detail:        detail,
		Cause:         cause,
	}
}
