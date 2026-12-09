package nsqcodec

import (
	"encoding/hex"
	"errors"
	"fmt"
)

// Wire constants for the NSQ V2 protocol.
const (
	// Magic is the four-byte protocol magic sent first by an NSQ client:
	// two ASCII spaces, 'V', '2' (0x20 0x20 0x56 0x32).
	Magic = "  V2"

	// MagicSize is the fixed length of Magic in bytes.
	MagicSize = 4

	// MsgIDSize is the fixed size of an NSQ MessageID on the wire: the
	// 16 ASCII hex characters used by MESSAGE frames and FIN/REQ lines.
	MsgIDSize = 16

	// DefaultMaxFrameSize is the default hard ceiling for every
	// length-prefixed unit (server frame declared size, client command
	// body length and MPUB outer body). It matches the audit proxy budget
	// of 16 MiB per frame buffer.
	DefaultMaxFrameSize = 16 << 20

	// DefaultReadChunkSize is the Decoder's internal read chunk size.
	DefaultReadChunkSize = 32 << 10

	// MaxCommandLine bounds a single text command line without a newline.
	// Legitimate NSQ command lines (topic/channel names are at most 64
	// characters) are far smaller; the cap prevents a newline-less flood
	// from growing the buffer without bound.
	MaxCommandLine = 64 << 10
)

// NSQ client command names.
const (
	CmdIdentify = "IDENTIFY"
	CmdPUB      = "PUB"
	CmdMPUB     = "MPUB"
	CmdRDY      = "RDY"
	CmdFIN      = "FIN"
	CmdREQ      = "REQ"
	CmdTOUCH    = "TOUCH"
	CmdSUB      = "SUB"
	CmdNOP      = "NOP"
	CmdCLS      = "CLS"
)

// FrameType is the four-byte type field of a server-to-client frame.
type FrameType uint32

const (
	// FrameResponse carries a text response such as "OK" or an IDENTIFY JSON.
	FrameResponse FrameType = 0
	// FrameError carries an "E_*" error string.
	FrameError FrameType = 1
	// FrameMessage carries a serialized Message.
	FrameMessage FrameType = 2
)

// String returns the canonical NSQ frame type name.
func (t FrameType) String() string {
	switch t {
	case FrameResponse:
		return "Response"
	case FrameError:
		return "Error"
	case FrameMessage:
		return "Message"
	default:
		return fmt.Sprintf("FrameType(%d)", uint32(t))
	}
}

// Mode selects the wire direction/framing of a stream.
type Mode uint8

const (
	// ModeClient decodes a client-to-server stream: the leading "  V2"
	// magic (unless SkipMagic is set) followed by text commands with
	// optional length-prefixed bodies.
	ModeClient Mode = iota
	// ModeServer decodes a server-to-client stream of
	// [u32 size][u32 type][data] frames.
	ModeServer
)

// Kind identifies the kind of record produced by a Decoder/Stream.
type Kind uint8

const (
	// KindMagic is the validated leading protocol magic.
	KindMagic Kind = iota + 1
	// KindCommand is a client text command (PUB/MPUB/FIN/RDY/...).
	KindCommand
	// KindFrame is a server binary frame (Response/Error/Message).
	KindFrame
)

// String returns a stable textual name for the record kind.
func (k Kind) String() string {
	switch k {
	case KindMagic:
		return "magic"
	case KindCommand:
		return "command"
	case KindFrame:
		return "frame"
	default:
		return fmt.Sprintf("Kind(%d)", uint8(k))
	}
}

// Config tunes a Decoder or Stream. Zero values are replaced by defaults.
type Config struct {
	// Mode selects client-command or server-frame decoding.
	Mode Mode

	// MaxFrameSize is the maximum accepted declared length for any
	// length-prefixed unit. A value <= 0 selects DefaultMaxFrameSize.
	MaxFrameSize int

	// ReadChunkSize is the Decoder read buffer size. A value <= 0 selects
	// DefaultReadChunkSize. Unused by Stream.
	ReadChunkSize int

	// SkipMagic skips the leading-magic expectation in ModeClient. It is
	// useful when an intermediary has already consumed the magic.
	SkipMagic bool
}

// normalized returns a copy with defaults applied.
func (c Config) normalized() Config {
	if c.MaxFrameSize <= 0 {
		c.MaxFrameSize = DefaultMaxFrameSize
	}
	if c.ReadChunkSize <= 0 {
		c.ReadChunkSize = DefaultReadChunkSize
	}
	return c
}

// MessageID is the fixed 16-byte NSQ message identifier. On the wire it is
// the 16 ASCII hex characters of the canonical ID.
type MessageID [MsgIDSize]byte

// String returns the wire/FIN form of the identifier (the raw 16 bytes,
// which are ASCII hex in valid NSQ traffic).
func (id MessageID) String() string { return string(id[:]) }

// Hex returns the 32-character hex encoding of the 16 raw bytes.
func (id MessageID) Hex() string { return hex.EncodeToString(id[:]) }

// IsHexASCII reports whether all 16 bytes are ASCII hex digits.
func (id MessageID) IsHexASCII() bool {
	for _, b := range id {
		if !isHexDigit(b) {
			return false
		}
	}
	return true
}

func isHexDigit(b byte) bool {
	return (b >= '0' && b <= '9') || (b >= 'a' && b <= 'f') || (b >= 'A' && b <= 'F')
}

// ParseMessageID parses a canonical 16-byte MessageID token (the FIN/REQ
// argument or a MESSAGE-frame ID field copied verbatim). It rejects tokens
// of any other length so truncated IDs cannot be silently accepted.
func ParseMessageID(token string) (MessageID, error) {
	var id MessageID
	if len(token) != MsgIDSize {
		return id, fmt.Errorf("%w: token length %d, want %d", ErrBadMessageID, len(token), MsgIDSize)
	}
	copy(id[:], token)
	return id, nil
}

// Sentinel errors. Callers should use errors.Is to match failure classes.
var (
	// ErrBadMagic means the leading four bytes are not "  V2".
	ErrBadMagic = errors.New("nsqcodec: invalid NSQ V2 magic")

	// ErrFrameTooLarge means a length declaration exceeds Config.MaxFrameSize.
	// No payload of the declared size is allocated.
	ErrFrameTooLarge = errors.New("nsqcodec: declared length exceeds maximum frame size")

	// ErrFrameLength means a server frame size is smaller than the 4-byte
	// type field (or otherwise impossible).
	ErrFrameLength = errors.New("nsqcodec: invalid frame length")

	// ErrLineTooLong means a command line exceeded MaxCommandLine before LF.
	ErrLineTooLong = errors.New("nsqcodec: command line too long")

	// ErrEmptyLine means a blank command line was encountered.
	ErrEmptyLine = errors.New("nsqcodec: empty command line")

	// ErrMPUBBounds means an MPUB sub-message length runs past the outer
	// MPUB body boundary.
	ErrMPUBBounds = errors.New("nsqcodec: MPUB sub-message exceeds outer body boundary")

	// ErrMPUBCount means the MPUB message count is inconsistent with the
	// body (count too large for the bytes, missing entries or trailing bytes).
	ErrMPUBCount = errors.New("nsqcodec: MPUB message count is inconsistent with body")

	// ErrMessageLayout means a MESSAGE frame payload does not match the fixed
	// timestamp/attempts/ID/body-length layout.
	ErrMessageLayout = errors.New("nsqcodec: malformed MESSAGE frame layout")

	// ErrBadMessageID means a FIN/REQ/TOUCH identifier is not exactly 16 bytes.
	ErrBadMessageID = errors.New("nsqcodec: MessageID must be exactly 16 bytes")

	// ErrUnknownFrameType means a server frame carries a type outside 0..2.
	ErrUnknownFrameType = errors.New("nsqcodec: unknown server frame type")

	// ErrNeedMore is returned by Stream.Decode when the buffered bytes do
	// not yet contain a complete record. The caller should Feed more bytes
	// and call Decode again.
	ErrNeedMore = errors.New("nsqcodec: incomplete record, more bytes required")
)

// ProtocolError describes a protocol violation at a known stream offset.
// Fatal framing violations are returned as the Decode/Next error with a
// nil record; non-fatal payload violations are attached to the returned
// Record as Record.Err (and also returned as the Decode/Next error when
// using Stream.Decode directly).
type ProtocolError struct {
	// Op is the decoding phase that detected the problem.
	Op string
	// Offset is the stream offset of the start of the offending record.
	Offset int64
	// Err is the wrapped sentinel error (usable with errors.Is).
	Err error
	// Detail is a human-readable description.
	Detail string
}

// Error implements error.
func (e *ProtocolError) Error() string {
	if e.Detail != "" {
		return fmt.Sprintf("nsqcodec: %s at offset %d: %v: %s", e.Op, e.Offset, e.Err, e.Detail)
	}
	return fmt.Sprintf("nsqcodec: %s at offset %d: %v", e.Op, e.Offset, e.Err)
}

// Unwrap exposes the sentinel for errors.Is/As.
func (e *ProtocolError) Unwrap() error { return e.Err }

func protocolError(op string, offset int64, sentinel error, format string, args ...any) *ProtocolError {
	return &ProtocolError{
		Op:     op,
		Offset: offset,
		Err:    sentinel,
		Detail: fmt.Sprintf(format, args...),
	}
}
