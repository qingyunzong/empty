package mcodec

import "errors"

// Protocol selects the wire format spoken by a connection.
type Protocol uint8

const (
	// ProtocolUnknown means no byte has been inspected yet.
	ProtocolUnknown Protocol = 0
	// ProtocolBinary is the Memcached binary protocol (magic 0x80/0x81).
	ProtocolBinary Protocol = 1
	// ProtocolMeta is the Memcached Meta Text protocol.
	ProtocolMeta Protocol = 2
)

// FrameKind distinguishes request frames from response frames.
type FrameKind uint8

const (
	KindRequest  FrameKind = 1
	KindResponse FrameKind = 2
)

// DefaultMaxFrameSize is used when Config.MaxFrameSize is left zero.
const DefaultMaxFrameSize = 1 << 20 // 1 MiB

// Config configures a Decoder.
type Config struct {
	// MaxFrameSize bounds the complete on-wire size of a single frame,
	// header included. Zero selects DefaultMaxFrameSize.
	MaxFrameSize int
	// Protocol forces a wire protocol. Zero enables auto-detection.
	Protocol Protocol
	// PermissiveFlags keeps unknown Meta flag tokens instead of rejecting
	// them. Duplicate and structurally malformed tokens remain errors.
	PermissiveFlags bool
}

var (
	// ErrNeedMoreData indicates the buffered bytes do not yet contain a
	// complete frame. Feeding more bytes and calling Next again resolves it.
	ErrNeedMoreData = errors.New("mcodec: incomplete frame, more data required")
	// ErrFrameTooLarge indicates a frame exceeds Config.MaxFrameSize.
	ErrFrameTooLarge = errors.New("mcodec: frame exceeds configured maximum size")
	// ErrBadMagic indicates a binary frame carries an unknown magic byte.
	ErrBadMagic = errors.New("mcodec: invalid binary protocol magic byte")
	// ErrBinaryBodyUnderflow indicates key_length+extras_length exceeds
	// total_body_length in a binary frame header.
	ErrBinaryBodyUnderflow = errors.New("mcodec: binary key/extras length exceeds body length")
	// ErrTruncated indicates the stream ended in the middle of a frame.
	ErrTruncated = errors.New("mcodec: truncated frame at end of stream")
	// ErrUnknownCommand indicates an unrecognized Meta command verb.
	ErrUnknownCommand = errors.New("mcodec: unknown meta command")
	// ErrUnknownFlag indicates a Meta flag token is not in the flag table.
	ErrUnknownFlag = errors.New("mcodec: unknown meta flag token")
	// ErrDuplicateFlag indicates the same Meta flag letter appears twice.
	ErrDuplicateFlag = errors.New("mcodec: duplicate meta flag token")
	// ErrMalformedFlag indicates a flag token violates its value arity.
	ErrMalformedFlag = errors.New("mcodec: malformed meta flag token")
	// ErrIllegalWhitespace indicates a Meta line contains illegal spacing.
	ErrIllegalWhitespace = errors.New("mcodec: illegal whitespace in meta line")
	// ErrIllegalByte indicates a non-printable byte where text is required.
	ErrIllegalByte = errors.New("mcodec: illegal byte in meta line")
	// ErrInvalidMetaArgument indicates a positional Meta argument is bad.
	ErrInvalidMetaArgument = errors.New("mcodec: invalid meta positional argument")
	// ErrValueTerminator indicates a Meta value block is not CRLF terminated.
	ErrValueTerminator = errors.New("mcodec: meta value block missing CRLF terminator")
)
