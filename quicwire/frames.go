package quicwire

// Frame type bytes from RFC 9000, Section 19.
const (
	TypePadding                  = 0x00
	TypePing                     = 0x01
	TypeAck                      = 0x02
	TypeAckECN                   = 0x03
	TypeResetStream              = 0x04
	TypeStopSending              = 0x05
	TypeCrypto                   = 0x06
	TypeNewToken                 = 0x07
	TypeStream                   = 0x08 // low 3 bits are OFF/LEN/FIN flags
	TypeConnectionClose          = 0x1c
	TypeApplicationClose         = 0x1d
	TypeHandshakeDone            = 0x1e
	TypeMaxData                  = 0x10
	TypeMaxStreamData            = 0x11
	TypeMaxStreamsBidi           = 0x12
	TypeMaxStreamsUni            = 0x13
	TypeDataBlocked              = 0x14
	TypeStreamDataBlocked        = 0x15
	TypeStreamsBlockedBidi       = 0x16
	TypeStreamsBlockedUni        = 0x17
	TypeNewConnectionID          = 0x18
	TypeRetireConnectionID       = 0x19
	TypePathChallenge            = 0x1a
	TypePathResponse             = 0x1b
	TypeMaxStreamsLimit          = 1 << 60
	maxConnectionIDLength        = 20
	defaultMaxFrameSize    int64 = 65536
)

// STREAM frame flag bits (OR-ed onto TypeStream).
const (
	StreamOff = 0x04 // Offset field present
	StreamLen = 0x02 // Length field present
	StreamFin = 0x01 // Fin bit set
)

// Frame is implemented by every concrete frame type. The unexported marker
// keeps the set closed to the frames defined by this package.
type Frame interface {
	appendTo(dst []byte) ([]byte, error)
	frameMarker()
}

type paddingFrame struct{}

// PaddingFrame represents one PADDING frame (a single zero byte).
type PaddingFrame struct{}

// PingFrame carries no payload.
type PingFrame struct{}

// ResetStreamFrame terminates a stream early (RFC 9000 Section 19.4).
type ResetStreamFrame struct {
	StreamID  uint64
	AppCode   uint64
	FinalSize uint64
}

// StopSendingFrame requests peer to stop sending on a stream (19.5).
type StopSendingFrame struct {
	StreamID uint64
	AppCode  uint64
}

// AckRange is one ACK Range block: ACKed packet numbers span
// [End, End+AckRange] except for the first block, whose length is FirstAckRange.
type AckRange struct {
	End      uint64 // smallest packet number in the block
	AckRange uint64 // additional packets above End within the block
}

// AckFrame carries both plain ACK (0x02) and ACK_ECN (0x03) frames. ECN is
// present when ECNCounts is non-nil.
type AckFrame struct {
	LargestAcked  uint64
	FirstAckRange uint64
	Ranges        []AckRange // additional blocks, decoded order
	ECNCounts     *ECNCounts // non-nil for ACK_ECN
}

// ECNCounts holds the three ECN counters of an ACK_ECN frame.
type ECNCounts struct {
	ECT0  uint64
	ECT1  uint64
	ECNCE uint64
}

// CryptoFrame carries CRYPTO data at an offset (19.6).
type CryptoFrame struct {
	Offset uint64
	Data   []byte
}

// NewTokenFrame provides a token to the server (19.7).
type NewTokenFrame struct {
	Token []byte
}

// StreamFrame carries stream data (19.8). LenPresent=false encodes a frame
// without a Length field, which consumes the rest of the packet/stream.
type StreamFrame struct {
	StreamID   uint64
	Offset     uint64
	Data       []byte
	Fin        bool
	LenPresent bool
	// OffsetPresent records whether the OFF header bit was set. It is implied
	// by a non-zero Offset, but an explicit zero offset can still carry the bit
	// on the wire; keeping it preserves byte-exact re-encoding.
	OffsetPresent bool
}

// MaxDataFrame advertises a connection-level flow-control limit (19.9).
type MaxDataFrame struct {
	MaximumData uint64
}

// MaxStreamDataFrame advertises a stream flow-control limit (19.10).
type MaxStreamDataFrame struct {
	StreamID    uint64
	MaximumData uint64
}

// MaxStreamsFrame limits the number of streams (19.11). Bidi selects 0x12 vs
// 0x13.
type MaxStreamsFrame struct {
	MaximumStreams uint64
	Bidi           bool
}

// DataBlockedFrame signals connection-level flow control blocked (19.12).
type DataBlockedFrame struct {
	MaximumData uint64
}

// StreamDataBlockedFrame signals stream flow control blocked (19.13).
type StreamDataBlockedFrame struct {
	StreamID    uint64
	MaximumData uint64
}

// StreamsBlockedFrame signals the stream count limit reached (19.14).
type StreamsBlockedFrame struct {
	MaximumStreams uint64
	Bidi           bool
}

// NewConnectionIDFrame issues a new connection ID (19.15).
type NewConnectionIDFrame struct {
	RetirePriorTo       uint64
	Sequence            uint64
	ConnectionID        []byte
	StatelessResetToken [16]byte
}

// RetireConnectionIDFrame retires a connection ID (19.16).
type RetireConnectionIDFrame struct {
	Sequence uint64
}

// PathChallengeFrame probes reachability (19.17).
type PathChallengeFrame struct {
	Data [8]byte
}

// PathResponseFrame answers a PATH_CHALLENGE (19.18).
type PathResponseFrame struct {
	Data [8]byte
}

// ConnectionCloseFrame covers CONNECTION_CLOSE (0x1c) and
// APPLICATION_CLOSE (0x1d) (19.19/19.20).
type ConnectionCloseFrame struct {
	Application bool
	Code        uint64
	FrameType   uint64 // only meaningful when Application is false
	Reason      []byte
}

// HandshakeDoneFrame carries no payload (19.21).
type HandshakeDoneFrame struct{}

func (PaddingFrame) frameMarker()             {}
func (PingFrame) frameMarker()                {}
func (*ResetStreamFrame) frameMarker()        {}
func (*StopSendingFrame) frameMarker()        {}
func (*AckFrame) frameMarker()                {}
func (*CryptoFrame) frameMarker()             {}
func (*NewTokenFrame) frameMarker()           {}
func (*StreamFrame) frameMarker()             {}
func (*MaxDataFrame) frameMarker()            {}
func (*MaxStreamDataFrame) frameMarker()      {}
func (*MaxStreamsFrame) frameMarker()         {}
func (*DataBlockedFrame) frameMarker()        {}
func (*StreamDataBlockedFrame) frameMarker()  {}
func (*StreamsBlockedFrame) frameMarker()     {}
func (*NewConnectionIDFrame) frameMarker()    {}
func (*RetireConnectionIDFrame) frameMarker() {}
func (*PathChallengeFrame) frameMarker()      {}
func (*PathResponseFrame) frameMarker()       {}
func (*ConnectionCloseFrame) frameMarker()    {}
func (HandshakeDoneFrame) frameMarker()       {}

var _ Frame = PaddingFrame{}
var _ Frame = PingFrame{}
var _ Frame = &ResetStreamFrame{}
var _ Frame = &StopSendingFrame{}
var _ Frame = &AckFrame{}
var _ Frame = &CryptoFrame{}
var _ Frame = &NewTokenFrame{}
var _ Frame = &StreamFrame{}
var _ Frame = &MaxDataFrame{}
var _ Frame = &MaxStreamDataFrame{}
var _ Frame = &MaxStreamsFrame{}
var _ Frame = &DataBlockedFrame{}
var _ Frame = &StreamDataBlockedFrame{}
var _ Frame = &StreamsBlockedFrame{}
var _ Frame = &NewConnectionIDFrame{}
var _ Frame = &RetireConnectionIDFrame{}
var _ Frame = &PathChallengeFrame{}
var _ Frame = &PathResponseFrame{}
var _ Frame = &ConnectionCloseFrame{}
var _ Frame = HandshakeDoneFrame{}
