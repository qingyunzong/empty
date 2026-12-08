package sshwire

import (
	"errors"
	"fmt"
)

// Sentinel errors. Every protocol defect produced by this package can be
// matched against one of these with errors.Is; additional context is carried
// by ProtocolError.
var (
	// ErrTruncated means the stream ends (or has not delivered enough bytes
	// yet) while a frame is still incomplete. It is a resumable condition for
	// a streaming reader: feed more bytes and retry.
	ErrTruncated = errors.New("sshwire: truncated/incomplete frame")

	// ErrVersionTooLong is returned when a version line exceeds the 255-byte
	// RFC 4253 limit, including its terminator.
	ErrVersionTooLong = errors.New("sshwire: version exchange line exceeds 255 bytes")

	// ErrMalformedVersion is returned when a version line is not a valid
	// "SSH-protoversion-softwareversion SP comments CR LF" identification.
	ErrMalformedVersion = errors.New("sshwire: malformed version exchange line")

	// ErrPacketTooLong is returned when the 31-bit packet_length exceeds the
	// configured limit or the RFC 35000 35000-byte hard ceiling.
	ErrPacketTooLong = errors.New("sshwire: packet_length exceeds limit")

	// ErrBadPaddingLength is returned when padding_length is impossible:
	// smaller than 4, or larger than the total (packet_length+4) frame.
	ErrBadPaddingLength = errors.New("sshwire: padding_length inconsistent with total length")

	// ErrBadBlockSize is returned when (packet_length+1) is not a multiple of
	// the negotiated cipher block size, or when the block size itself is
	// invalid.
	ErrBadBlockSize = errors.New("sshwire: packet length not aligned to cipher block size")

	// ErrMalformedMPInt is returned for non-minimal or otherwise illegal
	// RFC 4251 mpint encodings.
	ErrMalformedMPInt = errors.New("sshwire: malformed mpint")

	// ErrMalformedNameList is returned when a name-list contains an empty
	// element or bytes outside the RFC 4251 allowed character set.
	ErrMalformedNameList = errors.New("sshwire: malformed name-list")

	// ErrUnexpectedType is returned by typed frame parsers (KEXINIT, channel
	// control) when the leading message byte is not the expected one.
	ErrUnexpectedType = errors.New("sshwire: unexpected message type")

	// ErrReservedNonZero is returned when a MUST-be-zero reserved field
	// (e.g. the KEXINIT trailing uint32) contains non-zero bytes.
	ErrReservedNonZero = errors.New("sshwire: reserved field is not zero")
)

// ProtocolError wraps a sentinel defect with the byte offset at which it was
// detected in the stream fed to the reader (best effort, monotonic).
type ProtocolError struct {
	Op     string // operation during which the defect was detected
	Offset int64  // absolute offset of the defect in the fed byte stream
	Err    error  // wrapped sentinel error
	Detail string // optional human-readable detail
}

func (e *ProtocolError) Error() string {
	if e.Detail != "" {
		return fmt.Sprintf("sshwire: %s at offset %d: %s: %v", e.Op, e.Offset, e.Detail, e.Err)
	}
	return fmt.Sprintf("sshwire: %s at offset %d: %v", e.Op, e.Offset, e.Err)
}

func (e *ProtocolError) Unwrap() error { return e.Err }

// Is allows ProtocolError values to match their wrapped sentinel even when the
// receiver is compared against another ProtocolError carrying the same cause.
func (e *ProtocolError) Is(target error) bool {
	t, ok := target.(*ProtocolError)
	if !ok {
		return false
	}
	return errors.Is(e.Err, t.Err)
}

func fail(off int64, op string, cause error, detail string) error {
	return &ProtocolError{Op: op, Offset: off, Err: cause, Detail: detail}
}
