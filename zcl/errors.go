package zcl

import "errors"

// Sentinel errors. Every decode/encode failure wraps one of these so callers
// can classify problems with errors.Is.
var (
	// ErrTruncated indicates that the input ended before a complete unit could
	// be decoded. Feeding more bytes is the correct recovery action.
	ErrTruncated = errors.New("zcl: truncated input")

	// ErrReserved indicates that a bit or byte the ZCL specification marks as
	// reserved was set to a non-zero value.
	ErrReserved = errors.New("zcl: reserved field is non-zero")

	// ErrFrameType indicates that the frame type field held an unassigned value.
	ErrFrameType = errors.New("zcl: invalid frame type")

	// ErrManufacturer indicates that the manufacturer code and the
	// manufacturer-specific flag disagree (e.g. a non-zero code without the flag).
	ErrManufacturer = errors.New("zcl: inconsistent manufacturer-specific state")

	// ErrUnknownType indicates that an attribute data type id is not assigned.
	ErrUnknownType = errors.New("zcl: unknown attribute data type")

	//	ErrBoolValue indicates that a boolean attribute carried a value other than
	//	0x00 (false) or 0x01 (true).
	ErrBoolValue = errors.New("zcl: invalid boolean value")

	// ErrLength indicates that a length prefix was valid in isolation but
	// exceeded the bytes actually available in the frame.
	ErrLength = errors.New("zcl: length exceeds remaining bytes")

	// ErrLengthOverflow indicates that a length or count could not fit the
	// width the ZCL format assigns to it.
	ErrLengthOverflow = errors.New("zcl: length/count overflow")

	// ErrNestedTooDeep indicates that a composite value nested further than the
	// hard decoding limit, which guards against maliciously recursive input.
	ErrNestedTooDeep = errors.New("zcl: composite nesting too deep")

	// ErrValue indicates that a Go value cannot represent the requested type
	// during encoding (wrong kind or out of range).
	ErrValue = errors.New("zcl: incompatible value for data type")

	// ErrOffset indicates that an OTA sub-element offset advanced past the end
	// of the stream.
	ErrOffset = errors.New("zcl: sub-element offset out of range")

	// ErrOffsetOverflow indicates that advancing an OTA sub-element offset would
	// wrap around the address space rather than simply run to the end.
	ErrOffsetOverflow = errors.New("zcl: sub-element offset overflow")
)
