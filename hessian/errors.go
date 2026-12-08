package hessian

import "errors"

// Sentinel errors returned by the codec. All malformed or policy-violating
// payloads surface as one of these (or an error wrapping them); a valid
// Decoder never panics.
var (
	// ErrTruncated is returned when the payload ends before a value is fully
	// read.
	ErrTruncated = errors.New("hessian: truncated payload")

	// ErrInvalidTag is returned for an unknown or context-invalid wire tag
	// (including the reserved 0x40/0x45/0x50 escape octets).
	ErrInvalidTag = errors.New("hessian: invalid wire tag")

	// ErrInvalidUTF8 is returned when a string chunk is not valid UTF-8.
	ErrInvalidUTF8 = errors.New("hessian: invalid utf-8 string data")

	// ErrRefOutOfRange is returned when a reference points at a slot that has
	// not been allocated in the current value graph.
	ErrRefOutOfRange = errors.New("hessian: reference index out of range")

	// ErrClassOutOfRange is returned when an object refers to a class
	// definition that has not been seen on the stream.
	ErrClassOutOfRange = errors.New("hessian: class definition index out of range")

	// ErrCircularGraph is returned when a reference would close a cycle
	// (e.g. a list or map containing itself) while cycles are disallowed.
	ErrCircularGraph = errors.New("hessian: circular object graph rejected")

	// ErrDepthExceeded is returned when the nesting depth exceeds the
	// configured MaxDepth.
	ErrDepthExceeded = errors.New("hessian: nesting depth exceeded")

	// ErrSizeLimit is returned when a string, binary blob, collection,
	// reference table or class-def table exceeds its configured limit.
	ErrSizeLimit = errors.New("hessian: configured size limit exceeded")

	// ErrBadLength is returned when a chunk or collection length is negative
	// or otherwise semantically invalid.
	ErrBadLength = errors.New("hessian: invalid declared length")

	// ErrTrailingData is returned by Decode when bytes remain after the
	// top-level value.
	ErrTrailingData = errors.New("hessian: trailing data after top-level value")

	// ErrUnsupportedValue is returned by the encoder for values it cannot
	// represent (e.g. NaN/Inf, channels, functions).
	ErrUnsupportedValue = errors.New("hessian: unsupported Go value")
)
