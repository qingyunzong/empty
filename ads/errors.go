package ads

import "fmt"

// Frame-level errors. All error values are wrapped with stream position
// information by Decoder and remain discoverable through errors.Is.
var (
	// ErrReserved is returned when a reserved header field is non-zero.
	ErrReserved = fmt.Errorf("ads: reserved field must be zero")
	// ErrLengthMismatch is returned when the outer AMS/TCP length does not
	// match the inner ADS data area length or when trailing bytes are present.
	ErrLengthMismatch = fmt.Errorf("ads: outer and inner length mismatch")
	// ErrTooLarge is returned when a declared length exceeds the configured
	// limit, preventing unbounded memory pre-allocation.
	ErrTooLarge = fmt.Errorf("ads: declared length exceeds limit")
	// ErrTruncated is returned when a network identifier or another fixed
	// header component is cut short.
	ErrTruncated = fmt.Errorf("ads: truncated frame")
	// ErrFlags is returned for illegal AMS/TCP state flag combinations.
	ErrFlags = fmt.Errorf("ads: illegal state flags")
	// ErrUnknownCommand is returned for unsupported ADS command identifiers.
	ErrUnknownCommand = fmt.Errorf("ads: unknown command id")
	// ErrInvalid is returned for malformed payload contents.
	ErrInvalid = fmt.Errorf("ads: invalid payload")
	// ErrStreamPoisoned is returned after a Decoder has already failed.
	ErrStreamPoisoned = fmt.Errorf("ads: decoder stream is poisoned after prior error")
)

// DecodeError wraps a decode failure with the byte offset of the offending
// frame within the connection stream. Offset is measured to the first byte
// of the frame and is independent of how the stream bytes were chunked.
type DecodeError struct {
	Offset int64
	Err    error
}

func (e *DecodeError) Error() string {
	return fmt.Sprintf("ads: decode error at stream offset %d: %v", e.Offset, e.Err)
}

func (e *DecodeError) Unwrap() error { return e.Err }

func decodeError(offset int64, err error) error {
	return &DecodeError{Offset: offset, Err: err}
}
