package nsqcodec

// Record is one decoded protocol unit.
//
// Unless noted otherwise, []byte fields are zero-copy views into the
// Decoder/Stream internal buffer and are only valid until the next call to
// Decoder.Next or Stream.Decode. Use Clone to retain a record.
type Record struct {
	// Kind selects which fields are populated.
	Kind Kind

	// Offset is the stream byte offset of the start of this record.
	Offset int64

	// Magic is the validated four-byte magic (KindMagic only).
	Magic []byte

	// Command is the uppercase command name (KindCommand only), e.g. "PUB".
	Command string
	// Line is the raw command line without its terminating LF.
	Line []byte
	// Args are the whitespace-separated tokens after the command name.
	Args [][]byte
	// Body is the length-prefixed body of IDENTIFY/PUB/MPUB.
	Body []byte
	// Topic is Args[0] for topic-scoped commands (PUB/MPUB/SUB).
	Topic []byte
	// RDY is the parsed count for RDY.
	RDY int64
	// Timeout is the parsed timeout in milliseconds for REQ.
	Timeout int64
	// ID is the fixed 16-byte identifier parsed from FIN/REQ/TOUCH.
	// It is zero when the token was not exactly 16 bytes; RawID still
	// holds the original token for audit.
	ID MessageID
	// RawID is the unmodified identifier token from FIN/REQ/TOUCH.
	RawID []byte
	// MPUB is the validated nested MPUB container (MPUB commands only).
	MPUB *MPUB

	// FrameType is the server frame type (KindFrame only).
	FrameType FrameType
	// FrameData is the frame payload following the 4-byte type field.
	FrameData []byte
	// Timestamp is the MESSAGE timestamp in Unix nanoseconds.
	Timestamp int64
	// Attempts is the MESSAGE delivery attempt count.
	Attempts uint16
	// MessageID is the fixed 16-byte identifier of a MESSAGE frame.
	MessageID MessageID
	// MessageBody is the MESSAGE payload.
	MessageBody []byte

	// Err carries a non-fatal protocol violation detected inside an
	// otherwise fully framed record (for example an MPUB bounds error or a
	// truncated FIN identifier). The decoder remains aligned and continues
	// with the next record. Fatal framing errors are returned as the
	// Decode/Next error with a nil record.
	Err error
}

// HasError reports whether the record carried a non-fatal validation error.
func (r *Record) HasError() bool { return r != nil && r.Err != nil }

// Clone returns a deep copy of the record and all byte views so it can be
// retained across subsequent decoder calls. The Err value is shared because
// error values are treated as immutable.
func (r *Record) Clone() *Record {
	if r == nil {
		return nil
	}
	clone := *r
	clone.Magic = cloneBytes(r.Magic)
	clone.Line = cloneBytes(r.Line)
	clone.Body = cloneBytes(r.Body)
	clone.Topic = cloneBytes(r.Topic)
	clone.RawID = cloneBytes(r.RawID)
	clone.FrameData = cloneBytes(r.FrameData)
	clone.MessageBody = cloneBytes(r.MessageBody)
	if r.Args != nil {
		clone.Args = make([][]byte, len(r.Args))
		for i, arg := range r.Args {
			clone.Args[i] = cloneBytes(arg)
		}
	}
	if r.MPUB != nil {
		clone.MPUB = r.MPUB.Clone()
	}
	return &clone
}

func cloneBytes(src []byte) []byte {
	if src == nil {
		return nil
	}
	dst := make([]byte, len(src))
	copy(dst, src)
	return dst
}
