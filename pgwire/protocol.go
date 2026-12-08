// Package pgwire implements an incremental, allocation-light streaming frame
// decoder and encoder for the PostgreSQL frontend/backend wire protocol
// version 3.0.
//
// The decoder is driven one arbitrary byte chunk at a time. It never blocks
// waiting for more data: every malformed frame is reported through an error
// value and the framer either drains the declared bytes (so parsing can
// resume on the next frame) or enters a hard error state that requires an
// explicit Reset. No malformed input can make the decoder panic or corrupt
// the state used for subsequent, well-formed frames.
package pgwire

import "errors"

// Protocol version sent in the StartupMessage body.
const ProtocolVersion = 196608 // 3.0

// Special request codes carried by untyped startup-phase length-prefixed
// messages.
const (
	SSLRequestCode    = 80877103
	GSSENCRequestCode = 80877104
	CancelRequestCode = 80877102
)

// Negotiation response bytes returned by the server to SSLRequest /
// GSSENCRequest. They are the only single-byte messages on the wire.
const (
	NegotiateSSL = 'S'
	NegotiateNo  = 'N'
	NegotiateGSS = 'G'
)

// DefaultMaxFrameSize bounds a single frame (type tag + length word +
// payload). It mirrors the practical PostgreSQL maximum: the 4-byte length
// field includes itself, so the largest representable frame is 1 GiB + 1.
const DefaultMaxFrameSize = 1<<30 + 1

// minFrameCap is the smallest accepted frame limit.
const minFrameCap = 8

// Tag identifies the one-byte message type of a labelled (normal-phase)
// frame. Untyped startup-phase frames report TagStartup.
type Tag byte

const (
	TagStartup Tag = 0

	// Backend tags.
	TagAuthentication       Tag = 'R'
	TagBackendKeyData       Tag = 'K'
	TagParameterStatus      Tag = 'S'
	TagReadyForQuery        Tag = 'Z'
	TagRowDescription       Tag = 'T'
	TagDataRow              Tag = 'D'
	TagCommandComplete      Tag = 'C'
	TagEmptyQueryResponse   Tag = 'I'
	TagErrorResponse        Tag = 'E'
	TagNoticeResponse       Tag = 'N'
	TagParseComplete        Tag = '1'
	TagBindComplete         Tag = '2'
	TagCloseComplete        Tag = '3'
	TagNoData               Tag = 'n'
	TagPortalSuspended      Tag = 's'
	TagParameterDescription Tag = 't'

	// Frontend tags.
	TagQuery     Tag = 'Q'
	TagParse     Tag = 'P'
	TagBind      Tag = 'B'
	TagDescribe  Tag = 'D'
	TagExecute   Tag = 'E'
	TagClose     Tag = 'C'
	TagFlush     Tag = 'H'
	TagSync      Tag = 'S'
	TagTerminate Tag = 'X'

	// Copy.
	TagCopyData         Tag = 'd'
	TagCopyDone         Tag = 'c'
	TagCopyFail         Tag = 'f'
	TagCopyInResponse   Tag = 'G'
	TagCopyOutResponse  Tag = 'H'
	TagCopyBothResponse Tag = 'W'
)

// FrameKind classifies a decoded frame.
type FrameKind uint8

const (
	// KindLabeled is a normal tagged message: Tag + Int32 length + payload.
	KindLabeled FrameKind = iota + 1
	// KindStartup is an untyped startup-phase Int32 length + payload frame.
	KindStartup
	// KindNegotiation is a single 'S'/'N'/'G' response byte.
	KindNegotiation
)

// Phase selects framing mode.
type Phase uint8

const (
	// PhaseStartup parses untyped length-prefixed frames and negotiation
	// response bytes (used before the first labelled message).
	PhaseStartup Phase = iota + 1
	// PhaseNormal parses tagged type-byte frames.
	PhaseNormal
)

// Sentinel errors. All parser/framer failures are wrapped around one of
// these; callers can use errors.Is.
var (
	// ErrNeedMoreData means the current frame is incomplete; feed more bytes.
	ErrNeedMoreData = errors.New("pgwire: incomplete frame, need more data")
	// ErrBadLength is a hard error: the declared length is below 4, above
	// MaxInt32, or below the 8-byte minimum required by startup requests.
	ErrBadLength = errors.New("pgwire: declared frame length is invalid")
	// ErrFrameTooLarge means a frame exceeds Decoder.MaxFrameSize. The
	// decoder drains the declared bytes automatically and then resumes.
	ErrFrameTooLarge = errors.New("pgwire: frame exceeds maximum size")
	// ErrHardError means the decoder entered an unrecoverable state and
	// must be Reset before further frames can be produced.
	ErrHardError = errors.New("pgwire: decoder in hard error state")
	// ErrTruncated is returned by InputEOF while a frame is still pending.
	ErrTruncated = errors.New("pgwire: stream ended in the middle of a frame")
	// ErrUnterminatedString means a NUL-terminated string has no 0x00 byte.
	ErrUnterminatedString = errors.New("pgwire: string missing NUL terminator")
	// ErrCountMismatch means Bind format-code counts do not match parameters.
	ErrCountMismatch = errors.New("pgwire: bind parameter/format code count mismatch")
	// ErrOutOfBounds means a read ran past the message payload.
	ErrOutOfBounds = errors.New("pgwire: read past end of message")
	// ErrTrailingBytes means the message had unconsumed payload bytes.
	ErrTrailingBytes = errors.New("pgwire: trailing bytes after message fields")
	// ErrCopyAborted means a Copy sub-protocol ended without CopyDone.
	ErrCopyAborted = errors.New("pgwire: copy stream ended before CopyDone")
	// ErrNotInCopy means CopyDone/CopyFail arrived outside a copy sub-flow.
	ErrNotInCopy = errors.New("pgwire: copy terminator without an active copy")
)
