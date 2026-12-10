package eigrp

import (
	"errors"
	"fmt"
)

// Sentinel errors returned by the codec. Callers can use errors.Is to
// classify failures without parsing error strings.
var (
	// ErrShortPacket is returned when a frame carries fewer than the
	// mandatory 20 EIGRP header octets.
	ErrShortPacket = errors.New("eigrp: packet shorter than 20-byte header")
	// ErrInvalidVersion is returned for any version other than 2.
	ErrInvalidVersion = errors.New("eigrp: unsupported protocol version")
	// ErrInvalidOpcode is returned for opcodes outside the set registered
	// by RFC 7868 section 2.3.2.
	ErrInvalidOpcode = errors.New("eigrp: unsupported opcode")
	// ErrChecksum is returned when the header checksum does not validate
	// against the frame payload.
	ErrChecksum = errors.New("eigrp: checksum mismatch")
	// ErrTLVTooShort is returned when a TLV length field is smaller than
	// the four-byte TLV header.
	ErrTLVTooShort = errors.New("eigrp: tlv length field smaller than 4 bytes")
	// ErrTLVTruncated is returned when a recognized TLV body does not
	// contain all of its fixed-size fields.
	ErrTLVTruncated = errors.New("eigrp: tlv body truncated")
	// ErrTLVOverflow is returned when a TLV runs past the frame boundary.
	ErrTLVOverflow = errors.New("eigrp: tlv extends beyond packet boundary")
	// ErrTLVTooLarge is returned when an encoded TLV would exceed the
	// 16-bit TLV length field.
	ErrTLVTooLarge = errors.New("eigrp: tlv exceeds 65535 bytes")
	// ErrPrefixLength is returned when a destination prefix is longer
	// than the container address family (32 for IPv4, 128 for IPv6).
	ErrPrefixLength = errors.New("eigrp: destination prefix length exceeds address width")
	// ErrMalformedTLV is returned for structurally invalid TLV payloads
	// that do not match a more specific sentinel.
	ErrMalformedTLV = errors.New("eigrp: malformed tlv payload")
	// ErrTruncated is returned by the streaming Decoder at EOF when the
	// buffered bytes do not form a complete frame.
	ErrTruncated = errors.New("eigrp: truncated frame at end of stream")
	// ErrMemoryLimit is returned when appending stream bytes would exceed
	// the configured per-decoder memory ceiling.
	ErrMemoryLimit = errors.New("eigrp: decoder memory limit exceeded")
	// ErrNeedMore is returned by Decoder.Next when no complete frame is
	// currently buffered. It is not a permanent failure.
	ErrNeedMore = errors.New("eigrp: need more data")
	// ErrBroken is wrapped by the sticky failure stored after a fatal
	// decode rejection; the decoder must be Reset before reuse.
	ErrBroken = errors.New("eigrp: decoder permanently broken")
)

// RejectError annotates a fatal decode failure with the absolute byte
// offset of the offending frame inside the input byte stream. Reject
// positions are independent of how the stream was fragmented.
type RejectError struct {
	// Offset is the absolute stream offset of the first byte of the
	// frame that failed validation.
	Offset int64
	// Err is the wrapped sentinel describing the rejection reason.
	Err error
}

func (e *RejectError) Error() string {
	return fmt.Sprintf("eigrp: reject at stream offset %d: %v", e.Offset, e.Err)
}

// Unwrap exposes the wrapped sentinel for errors.Is/errors.As.
func (e *RejectError) Unwrap() error { return e.Err }
