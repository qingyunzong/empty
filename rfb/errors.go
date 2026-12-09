package rfb

import "errors"

// Sentinel errors returned by the decoder and encoder. All errors returned by
// this package wrap one of these values, so callers can use errors.Is.
var (
	// ErrTruncated means the stream ended (or the current chunk ended) inside a
	// message. On a decoder it is transient: feeding more bytes resumes
	// parsing. Encoders never return it.
	ErrTruncated = errors.New("rfb: truncated message")

	// ErrMalformed means the wire bytes violate the RFB framing rules.
	ErrMalformed = errors.New("rfb: malformed message")

	// ErrUnknownMessage means a server message type outside the supported set was
	// encountered. The stream cannot be resynchronized because its length is
	// unknown, so the decoder is poisoned.
	ErrUnknownMessage = errors.New("rfb: unknown server message type")

	// ErrUnsupportedEncoding means a rectangle announced an encoding that this
	// validator does not understand. Its payload length cannot be derived, so the
	// decoder is poisoned.
	ErrUnsupportedEncoding = errors.New("rfb: unsupported rectangle encoding")

	// ErrGeometryOverflow means x+width or y+height would exceed the 16-bit wire
	// range or overflow the configured viewport.
	ErrGeometryOverflow = errors.New("rfb: rectangle geometry out of range")

	// ErrOutsideViewport means a rectangle (or CopyRect source) is not fully
	// contained in the configured framebuffer viewport.
	ErrOutsideViewport = errors.New("rfb: rectangle outside viewport")

	// ErrLimitExceeded means a configured count or sub-stream size cap was hit.
	ErrLimitExceeded = errors.New("rfb: configured limit exceeded")

	// ErrBufferLimitExceeded means retaining the next chunk would breach
	// Config.MaxBuffered. The decoder is poisoned.
	ErrBufferLimitExceeded = errors.New("rfb: buffered input limit exceeded")

	// ErrDecompressLimit means the inflated ZRLE stream would exceed
	// Config.MaxDecompressed.
	ErrDecompressLimit = errors.New("rfb: ZRLE decompression limit exceeded")

	// ErrDecoderPoisoned is returned by Feed after an earlier hard error.
	ErrDecoderPoisoned = errors.New("rfb: decoder poisoned by previous error")

	// ErrInvalidConfig means a Config value contains contradictory or zero limits
	// that cannot be defaulted.
	ErrInvalidConfig = errors.New("rfb: invalid configuration")
)

func wrap(err error, detail string) error {
	if detail == "" {
		return err
	}
	return &wrapError{cause: err, msg: err.Error() + ": " + detail}
}

type wrapError struct {
	cause error
	msg   string
}

func (e *wrapError) Error() string { return e.msg }
func (e *wrapError) Unwrap() error { return e.cause }
