package sctp

import (
	"errors"
	"fmt"
)

// Sentinel errors returned by the package. Callers can use errors.Is to test
// for a specific failure class.
var (
	ErrShortPacket              = errors.New("sctp: packet shorter than 12-byte common header")
	ErrPacketTooLarge           = errors.New("sctp: packet exceeds configured maximum size")
	ErrChecksumMismatch         = errors.New("sctp: CRC-32C checksum mismatch")
	ErrTruncatedChunk           = errors.New("sctp: truncated chunk header")
	ErrChunkLengthTooSmall      = errors.New("sctp: chunk length is smaller than 4 bytes")
	ErrChunkLengthOverflow      = errors.New("sctp: chunk length exceeds remaining packet bytes")
	ErrChunkPaddingOverflow     = errors.New("sctp: chunk padding exceeds remaining packet bytes")
	ErrChunkValueTooLarge       = errors.New("sctp: chunk value too large to encode")
	ErrChunkTypeMismatch        = errors.New("sctp: chunk type does not match the requested parser")
	ErrSACKNotSACKType          = errors.New("sctp: chunk is not a SACK chunk")
	ErrSACKTooShort             = errors.New("sctp: SACK value shorter than 12 bytes")
	ErrSACKCountTooLarge        = errors.New("sctp: SACK element count does not fit uint16")
	ErrSACKGapBlocksOverflow    = errors.New("sctp: SACK gap ack block count exceeds parent chunk boundary")
	ErrSACKDuplicateTSNOverflow = errors.New("sctp: SACK duplicate TSN count exceeds parent chunk boundary")
	ErrSACKTrailingBytes        = errors.New("sctp: SACK contains trailing bytes")
	ErrParameterTooShort        = errors.New("sctp: truncated parameter header")
	ErrParameterLengthTooSmall  = errors.New("sctp: parameter length is smaller than 4 bytes")
	ErrParameterOverflow        = errors.New("sctp: parameter length exceeds parent chunk boundary")
	ErrParameterPaddingOverflow = errors.New("sctp: parameter padding exceeds parent chunk boundary")
	ErrDATATooShort             = errors.New("sctp: DATA chunk value shorter than 12 bytes")
	ErrINITTooShort             = errors.New("sctp: INIT/INIT-ACK chunk value shorter than 20 bytes")
	ErrNoPacket                 = errors.New("sctp: no complete packet buffered")
	ErrDecoderClosed            = errors.New("sctp: frame decoder is closed")
	ErrFrameTooLarge            = errors.New("sctp: framed packet exceeds configured maximum size")
	ErrInvalidFrame             = errors.New("sctp: frame length prefix is smaller than the SCTP common header")
	ErrShortBuffer              = errors.New("sctp: destination buffer is too short")
	ErrPanic                    = errors.New("sctp: recovered from unexpected panic")
	errNilVisitor               = errors.New("sctp: nil visitor")
)

// recoverError converts an unexpected panic into an ErrPanic-wrapped error.
// Every public decode/parse entry point defers this helper.
func recoverError(err *error) {
	if r := recover(); r != nil {
		*err = fmt.Errorf("%w: %v", ErrPanic, r)
	}
}
