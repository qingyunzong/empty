// Package tplcodec is a zero-allocation, streaming template decoder for the
// compact binary frames used on the high-frequency distribution bus.
//
// Wire format (all integers little-endian):
//
//	Frame
//	  [0:2]   preamble              0xA5, 0x5A
//	  [2:6]   frameLength uint32    total frame size, preamble and length included
//	  [6:14]  message header        templateID uint16, schemaID uint16,
//	                                version uint16, reserved uint16
//	  [14:...] body
//
// Body (SBE-like layout):
//   - root fixed block, exactly Template.BlockLength bytes;
//   - repeating groups in declaration order, each prefixed by a dimension
//     header (entry blockLength uint16, entry count uint32) followed by
//     count entries; every entry holds its fixed field block, then its
//     nested groups, then its variable-length fields;
//   - root variable-length fields in declaration order, each prefixed by a
//     uint16 byte count.
//
// Every length or count claimed by a frame is validated against the bytes
// that are actually present, so malformed or adversarial input produces a
// sentinel error instead of an out-of-range panic.
package tplcodec

import "errors"

// Sentinel errors returned by Decoder.Err and Schema.Register. All error
// values are package-level constants so that the decode hot path performs
// no allocations.
var (
	// ErrInvalidSchema is returned when a template or group specification is
	// self-contradictory, for example a fixed block whose declared fields do
	// not sum to BlockLength.
	ErrInvalidSchema = errors.New("tplcodec: invalid template schema")

	// ErrMalformedFrame is returned when a frame is shorter than the fixed
	// header or its preamble cannot be recovered.
	ErrMalformedFrame = errors.New("tplcodec: malformed frame")

	// ErrFrameTooLarge is returned when frameLength exceeds MaxFrameSize and
	// the frame can never fit the internal buffer.
	ErrFrameTooLarge = errors.New("tplcodec: frame larger than decoder buffer")

	// ErrBufferFull is returned by Write when a complete frame is already
	// waiting for Next; drain it and retry the same chunk.
	ErrBufferFull = errors.New("tplcodec: decoder buffer full, drain with Next")

	// ErrTruncatedHeader is returned when the body cannot hold the eight-byte
	// message header.
	ErrTruncatedHeader = errors.New("tplcodec: truncated message header")

	// ErrUnknownSchema is returned when the frame schemaID does not match the
	// decoder schema.
	ErrUnknownSchema = errors.New("tplcodec: unknown schema id")

	// ErrUnknownTemplate is returned when no template is registered for the
	// frame templateID.
	ErrUnknownTemplate = errors.New("tplcodec: unknown template id")

	// ErrBlockTooShort is returned when a fixed block (root or group entry)
	// carries fewer bytes than the minimum size required by its template.
	ErrBlockTooShort = errors.New("tplcodec: block length below template minimum")

	// ErrFieldOutOfBounds is returned when a fixed field would read past its
	// declared block region.
	ErrFieldOutOfBounds = errors.New("tplcodec: field crosses block boundary")

	// ErrTruncatedGroup is returned when a repeating group dimension header
	// cannot be read completely.
	ErrTruncatedGroup = errors.New("tplcodec: truncated repeating group header")

	// ErrGroupBudget is returned when the count*blockLength product overflows
	// or cannot be paid from the bytes remaining in the frame.
	ErrGroupBudget = errors.New("tplcodec: repeating group exceeds frame budget")

	// ErrGroupDepth is returned when nested repeating groups exceed
	// MaxGroupDepth.
	ErrGroupDepth = errors.New("tplcodec: repeating group nesting too deep")

	// ErrVarDataOutOfBounds is returned when a variable-length field claims
	// more bytes than remain in the frame.
	ErrVarDataOutOfBounds = errors.New("tplcodec: variable field crosses frame boundary")
)
