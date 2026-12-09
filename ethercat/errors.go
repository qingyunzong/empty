package ethercat

import "errors"

// Structural and semantic sentinel errors. Every error returned by the
// decoders is either one of these values or wraps one (see FrameError).
var (
	// ErrEmptyFrame is returned for a zero-length frame or a frame header
	// whose 11-bit length field is zero.
	ErrEmptyFrame = errors.New("ethercat: empty frame")
	// ErrTruncated is returned when the input ends before the bytes promised
	// by a frame or datagram header.
	ErrTruncated = errors.New("ethercat: truncated input")
	// ErrFrameLength is returned when the outer 11-bit frame length does not
	// equal the exact sum of the nested datagram encodings.
	ErrFrameLength = errors.New("ethercat: frame length does not close over datagram chain")
	// ErrBadType is returned when the frame header type nibble is not 1
	// (EtherCAT command datagrams).
	ErrBadType = errors.New("ethercat: unsupported frame type")
	// ErrReservedBit is returned when a reserved header bit is set while the
	// policy requires strict wire compliance.
	ErrReservedBit = errors.New("ethercat: reserved header bit set")
	// ErrUnknownCommand is returned for command codes outside the IEC 61158
	// defined range (0x00-0x0E).
	ErrUnknownCommand = errors.New("ethercat: unknown datagram command")
	// ErrOversized is returned when a datagram payload or the summed frame
	// payload exceeds the 11-bit, 2047-byte wire limit.
	ErrOversized = errors.New("ethercat: payload exceeds 2047-byte wire limit")
	// ErrMoreAtEnd is returned when the last physical datagram still has the
	// M (More) flag set.
	ErrMoreAtEnd = errors.New("ethercat: M flag set on datagram at payload end")
	// ErrChainNotClosed is returned when a datagram clears M while the frame
	// still declares unconsumed payload bytes.
	ErrChainNotClosed = errors.New("ethercat: datagram chain closed before frame length consumed")
	// ErrAddressOverflow is returned when an offset or logical address plus
	// the datagram length wraps past its 16/32-bit address space.
	ErrAddressOverflow = errors.New("ethercat: addressing field overruns address space")
	// ErrAlignment is returned for an odd-width or odd-offset access into the
	// distributed-clock register window (0x0900-0x09FF).
	ErrAlignment = errors.New("ethercat: unaligned distributed-clock register access")
	// ErrWKC is returned by working-counter checks when the observed WKC does
	// not match the topology-derived expectation.
	ErrWKC = errors.New("ethercat: working counter mismatch")
)

// FrameError locates a validation failure inside a stream of frames. The
// Frame field is 0 for the single-frame DecodeFrame API and 1-based for
// StreamDecoder; Datagram is the 0-based index within the frame.
type FrameError struct {
	Frame    int
	Datagram int
	Op       string
	Err      error
}

func (e *FrameError) Error() string {
	return "ethercat: frame " + itoa(e.Frame) + " datagram " + itoa(e.Datagram) +
		" (" + e.Op + "): " + e.Err.Error()
}

// Unwrap exposes the wrapped sentinel error for errors.Is/errors.As.
func (e *FrameError) Unwrap() error { return e.Err }

func itoa(n int) string {
	if n == 0 {
		return "0"
	}
	neg := n < 0
	if neg {
		n = -n
	}
	var buf [20]byte
	i := len(buf)
	for n > 0 {
		i--
		buf[i] = byte('0' + n%10)
		n /= 10
	}
	if neg {
		i--
		buf[i] = '-'
	}
	return string(buf[i:])
}
