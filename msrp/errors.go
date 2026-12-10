package msrp

import "errors"

var (
	ErrInvalidFrame             = errors.New("msrp: invalid frame")
	ErrHeaderTooLarge           = errors.New("msrp: header block exceeds limit")
	ErrBodyTooLarge             = errors.New("msrp: body exceeds limit")
	ErrInputTooLarge            = errors.New("msrp: buffered input exceeds limit")
	ErrInvalidTransactionID     = errors.New("msrp: invalid transaction id")
	ErrInvalidHeader            = errors.New("msrp: invalid header")
	ErrInvalidEndSentinel       = errors.New("msrp: invalid end sentinel")
	ErrWildcardByteRange        = errors.New("msrp: wildcard byte range is not permitted")
	ErrInvalidByteRange         = errors.New("msrp: invalid byte range")
	ErrOverlappingByteRange     = errors.New("msrp: overlapping or non-contiguous byte range")
	ErrMissingByteRange         = errors.New("msrp: missing byte range")
	ErrMissingMessageID         = errors.New("msrp: missing message id")
	ErrInconsistentContinuation = errors.New("msrp: continuation flag does not match byte range")
	ErrSessionMemoryLimit       = errors.New("msrp: session memory limit exceeded")
	ErrChunkTooLarge            = errors.New("msrp: chunk exceeds declared message size")
)
