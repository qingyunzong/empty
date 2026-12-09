package coaptcp

import "errors"

// Sentinel errors returned by the codec. Callers can use errors.Is to detect a
// failure class regardless of the wrapping context.
var (
	// ErrTruncatedFrame indicates that the stream ended before a complete
	// frame or message had been received.
	ErrTruncatedFrame = errors.New("coaptcp: truncated frame")

	// ErrZeroLength indicates that the Length field of a frame is zero.
	// RFC 8323 reserves the zero-length CoAP-over-TCP message for silent
	// discard, so the codec rejects it rather than emitting an empty frame.
	ErrZeroLength = errors.New("coaptcp: zero-length frame")

	// ErrFrameTooLong indicates that the declared frame length exceeds the
	// configured limit or the representable CoAP-over-TCP maximum.
	ErrFrameTooLong = errors.New("coaptcp: frame length too large")

	// ErrLengthOverflow indicates that an unsigned extended length
	// (frame Length nibble 13/14/15 or an option Delta/Length extension)
	// would overflow the host integer range when accumulated.
	ErrLengthOverflow = errors.New("coaptcp: extended length overflow")

	// ErrTokenTooLong indicates that the 4-bit Token Length nibble declares
	// more than the RFC 7252 maximum of eight token bytes.
	ErrTokenTooLong = errors.New("coaptcp: token length exceeds 8 bytes")

	// ErrInvalidCode indicates that the Code field is not a valid
	// 3-bit class / 5-bit detail CoAP code.
	ErrInvalidCode = errors.New("coaptcp: invalid code")

	// ErrInvalidOption indicates a malformed option: reserved nibble 15,
	// out-of-range option number, reserved option 0, or non-ascending order.
	ErrInvalidOption = errors.New("coaptcp: invalid option")

	// ErrPayloadMarker indicates a disallowed 0xFF Payload Marker: either
	// it appears in an option nibble position while parsing options, or it
	// terminates an empty (zero-byte) payload.
	ErrPayloadMarker = errors.New("coaptcp: invalid payload marker")

	// ErrTrailingBytes indicates that bytes remain after the whole framed
	// message has been decoded.
	ErrTrailingBytes = errors.New("coaptcp: trailing bytes in frame")

	// ErrInvalidBlock indicates a malformed Block1/Block2 option value.
	ErrInvalidBlock = errors.New("coaptcp: invalid block option")

	// ErrInvalidBERT indicates that a BERT (SZX=7) block violates the
	// RFC 8323 block-size, block-number or payload-alignment rules.
	ErrInvalidBERT = errors.New("coaptcp: invalid BERT block transfer")
)
