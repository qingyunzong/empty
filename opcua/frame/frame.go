// Package frame implements strict encoding, decoding and validation of the
// OPC UA Binary TCP framing layer (OPC 10000-6, UACP connection messages and
// UASC MessageChunks) used by industrial protocol proxies.
//
// Wire layout of every MessageChunk:
//
//	Offset  Size  Field
//	0       3     MessageType ASCII: HEL | ACK | ERR | MSG | OPN | CLO
//	3       1     IsFinal/ChunkType ASCII: 'C' intermediate | 'F' final | 'A' abort
//	4       4     MessageSize, UInt32 little-endian, includes the 8-byte header
//
// The package enforces the normative type/chunk combination matrix, per-type
// payload bounds, length-prefixed header boundaries, negotiated buffer caps
// and per-direction sequence ordering. It is safe for concurrent use of the
// stateless Codec and the mutex-protected Writer; the streaming Reader and
// Assembler are designed for one connection/goroutine each but are also safe
// to share.
package frame

import (
	"errors"
	"fmt"
)

// HeaderSize is the fixed 8-byte MessageHeader size (3+1+4).
const HeaderSize = 8

// Wire size limits defined by OPC 10000-6.
const (
	// MaxSpecStringLength is the normative 4096-byte cap for EndpointUrl,
	// Error Reason and abort Reason strings.
	MaxSpecStringLength = 4096

	// MinBufferSizeRSA is the minimum negotiated buffer size when RSA-based
	// asymmetric security is used.
	MinBufferSizeRSA uint32 = 8192

	// MinBufferSizeECC is the minimum negotiated buffer size when ECC-based
	// asymmetric security is used.
	MinBufferSizeECC uint32 = 1024
)

// MessageType identifies the three-byte ASCII MessageType field.
type MessageType string

const (
	TypeHello              MessageType = "HEL" // Hello (UACP)
	TypeAcknowledge        MessageType = "ACK" // Acknowledge (UACP)
	TypeError              MessageType = "ERR" // Error (UACP)
	TypeMessage            MessageType = "MSG" // secured service MessageChunk
	TypeOpenSecureChannel  MessageType = "OPN" // OpenSecureChannel
	TypeCloseSecureChannel MessageType = "CLO" // CloseSecureChannel
)

// ChunkType is the one-byte IsFinal field.
type ChunkType byte

const (
	ChunkIntermediate ChunkType = 'C' // intermediate chunk of a multi-chunk Message
	ChunkFinal        ChunkType = 'F' // final (or only) chunk
	ChunkAbort        ChunkType = 'A' // final chunk aborting the Message
)

// Sentinel errors. Callers should use errors.Is to classify failures; the
// structured errors (SequenceError, AbortError) additionally carry fields.
var (
	// ErrShortHeader is returned when fewer than HeaderSize bytes are available.
	ErrShortHeader = errors.New("opcua/frame: short MessageHeader")

	// ErrUnknownMessageType is returned for a MessageType outside the six
	// supported values (including RHE or arbitrary bytes).
	ErrUnknownMessageType = errors.New("opcua/frame: unknown MessageType")

	// ErrBadChunkType is returned when IsFinal is not one of C, F, A.
	ErrBadChunkType = errors.New("opcua/frame: invalid IsFinal chunk flag")

	// ErrIllegalCombination is returned for a MessageType/IsFinal pair that the
	// specification forbids (IsFinal is only meaningful for MSG and must be F
	// for HEL/ACK/ERR/OPN/CLO).
	ErrIllegalCombination = errors.New("opcua/frame: illegal MessageType/IsFinal combination")

	// ErrMessageSizeTooSmall is returned when the little-endian MessageSize is
	// smaller than the 8-byte header (or below a type-specific minimum).
	ErrMessageSizeTooSmall = errors.New("opcua/frame: MessageSize below minimum")

	// ErrMessageSizeTooLarge is returned when MessageSize exceeds the
	// configured hard cap or the negotiated receive buffer limit.
	ErrMessageSizeTooLarge = errors.New("opcua/frame: MessageSize exceeds negotiated buffer limit")

	// ErrTruncatedFrame is returned when the buffer holds fewer bytes than the
	// declared MessageSize. The streaming Reader keeps reading instead.
	ErrTruncatedFrame = errors.New("opcua/frame: truncated frame")

	// ErrBodyTooShort is returned when a fixed-width body field cannot be read.
	ErrBodyTooShort = errors.New("opcua/frame: frame body shorter than required")

	// ErrLengthPrefix is returned when an Int32 length prefix is invalid,
	// exceeds the remaining frame bytes or the configured field cap.
	ErrLengthPrefix = errors.New("opcua/frame: length-prefixed field out of bounds")

	// ErrTrailingBytes is returned when a frame contains bytes after the
	// exactly specified body fields.
	ErrTrailingBytes = errors.New("opcua/frame: trailing bytes after frame body")

	// ErrSequenceDisorder is returned when a chunk SequenceNumber is not the
	// expected next value on the direction's sequence space.
	ErrSequenceDisorder = errors.New("opcua/frame: SequenceNumber out of order")

	// ErrRequestIDMismatch is returned when chunks of one reassembled Message
	// carry different RequestIds.
	ErrRequestIDMismatch = errors.New("opcua/frame: RequestId mismatch within chunked Message")

	// ErrChunkLimit is returned when a Message exceeds MaxChunkCount.
	ErrChunkLimit = errors.New("opcua/frame: chunk count limit exceeded")

	// ErrMessageTooLarge is returned when reassembled payload exceeds
	// MaxMessageSize.
	ErrMessageTooLarge = errors.New("opcua/frame: reassembled Message exceeds MaxMessageSize")

	// ErrChannelMismatch is returned when a secure frame uses a
	// SecureChannelId different from the pinned channel.
	ErrChannelMismatch = errors.New("opcua/frame: SecureChannelId mismatch")

	// ErrAborted wraps AbortError and marks a peer-initiated chunk abort.
	ErrAborted = errors.New("opcua/frame: peer aborted chunked Message")

	// ErrNotSecureFrame is returned by Assembler.Feed for connection-layer
	// frames (HEL/ACK/ERR), which are routed separately by Session.
	ErrNotSecureFrame = errors.New("opcua/frame: not a secure-channel frame")
)

// Limits configures strict bounds used by Codec, Reader and Assembler.
//
// The zero value is not usable directly; construct it with DefaultLimits and
// override fields. Every limit is enforced on decode and encode alike.
type Limits struct {
	// MaxFrameSize is the maximum accepted MessageSize of a single chunk,
	// including the 8-byte header. For an inbound direction it should be set
	// to the negotiated receive buffer size advertised by the local endpoint
	// (HEL.ReceiveBufferSize for a client, ACK.ReceiveBufferSize for a
	// server). Defaults to DefaultMaxFrameSize.
	MaxFrameSize uint32

	// MaxMessageSize caps the total reassembled chunk payload of one service
	// Message. A zero value means no cap (the wire MaxMessageSize of 0 also
	// means unlimited in the protocol).
	MaxMessageSize uint32

	// MaxChunkCount caps the number of chunks reassembled for one Message.
	// Zero means no cap.
	MaxChunkCount uint32

	// MaxStringLength caps every length-prefixed String/ByteString payload
	// except the fields with dedicated spec caps below. Zero defaults to
	// DefaultMaxFieldLength (1 MiB).
	MaxStringLength int

	// MaxEndpointURLLength caps HEL.EndpointUrl bytes. Zero defaults to the
	// normative 4096.
	MaxEndpointURLLength int

	// MaxReasonLength caps ERR.Reason and abort Reason bytes. Zero defaults
	// to the normative 4096.
	MaxReasonLength int
}

// DefaultMaxFrameSize is the conservative hard per-chunk cap used when
// MaxFrameSize is zero (16 MiB). Negotiated deployments should set the actual
// buffer limit, typically 8192..65536 bytes.
const DefaultMaxFrameSize uint32 = 16 << 20

// DefaultMaxFieldLength is the fallback cap for certificate/URI-like fields.
const DefaultMaxFieldLength = 1 << 20

// DefaultLimits returns the recommended strict limits: a 16 MiB hard frame
// cap, 1 MiB generic field cap and the normative 4096 string caps.
func DefaultLimits() Limits {
	return Limits{
		MaxFrameSize:         DefaultMaxFrameSize,
		MaxMessageSize:       0,
		MaxChunkCount:        0,
		MaxStringLength:      DefaultMaxFieldLength,
		MaxEndpointURLLength: MaxSpecStringLength,
		MaxReasonLength:      MaxSpecStringLength,
	}
}

func (l Limits) normalized() Limits {
	if l.MaxFrameSize == 0 {
		l.MaxFrameSize = DefaultMaxFrameSize
	}
	if l.MaxStringLength <= 0 {
		l.MaxStringLength = DefaultMaxFieldLength
	}
	if l.MaxEndpointURLLength <= 0 {
		l.MaxEndpointURLLength = MaxSpecStringLength
	}
	if l.MaxReasonLength <= 0 {
		l.MaxReasonLength = MaxSpecStringLength
	}
	return l
}

// WithFrameCap returns a copy of l with the per-frame cap set to capBytes.
// It is the usual way to apply a negotiated buffer limit.
func (l Limits) WithFrameCap(capBytes uint32) Limits {
	l.MaxFrameSize = capBytes
	return l
}

// HelloBody is the HEL payload (Table: Hello Message).
type HelloBody struct {
	ProtocolVersion   uint32
	ReceiveBufferSize uint32 // largest chunk the sender can receive
	SendBufferSize    uint32 // largest chunk the sender will send
	MaxMessageSize    uint32 // 0 means no limit for responses
	MaxChunkCount     uint32
	EndpointURL       string
}

// AckBody is the ACK payload (Table: Acknowledge Message).
type AckBody struct {
	ProtocolVersion   uint32
	ReceiveBufferSize uint32
	SendBufferSize    uint32
	MaxMessageSize    uint32
	MaxChunkCount     uint32
}

// ErrorBody is the ERR payload: protocol version, TCP error code and reason.
type ErrorBody struct {
	ProtocolVersion uint32
	Code            uint32
	Reason          string
}

// SequenceHeader is the 8-byte SequenceHeader carried by MSG/OPN/CLO chunks.
type SequenceHeader struct {
	SequenceNumber uint32 // per-direction, per-chunk monotonic counter
	RequestID      uint32 // correlates chunks of one service request/response
}

// AsymmetricSecurityHeader is the OPN extension header with three
// length-prefixed fields. Nil byte slices encode as null (length prefix -1);
// non-nil empty slices encode as zero-length ByteString.
type AsymmetricSecurityHeader struct {
	SecurityPolicyURI             string
	SenderCertificate             []byte
	ReceiverCertificateThumbprint []byte
}

// AbortBody is the MSG + 'A' abort payload (Table: Message abort body):
// Error UInt32 followed by Reason String (<= 4096 bytes).
type AbortBody struct {
	Code   uint32
	Reason string
}

// Frame is one decoded MessageChunk.
//
// For frames returned by DecodeFrame, Payload and the certificate byte slices
// alias the input buffer; use Clone to obtain an independent copy. Frames
// returned by Reader.Next are always independent copies.
type Frame struct {
	MessageType MessageType
	ChunkType   ChunkType
	MessageSize uint32

	// Secure-channel header for MSG/OPN/CLO.
	SecureChannelID uint32
	SequenceNumber  uint32
	RequestID       uint32

	// Security header: SecurityTokenID for MSG/CLO, Asym for OPN.
	SecurityTokenID uint32
	Asym            *AsymmetricSecurityHeader

	// Typed connection-layer bodies (set for HEL/ACK/ERR).
	Hello *HelloBody
	Ack   *AckBody
	Error *ErrorBody

	// Abort is set for MSG with ChunkAbort after parsing the abort body.
	Abort *AbortBody

	// Payload is the bytes following all fixed and extension headers
	// (service chunk bytes, or secured body/signature bytes at the frame
	// layer). It is empty for fully parsed control frames.
	Payload []byte
}

// Seq returns the SequenceHeader values.
func (f Frame) Seq() SequenceHeader {
	return SequenceHeader{SequenceNumber: f.SequenceNumber, RequestID: f.RequestID}
}

// Clone returns a deep copy that owns all byte slices.
func (f Frame) Clone() Frame {
	out := f
	out.Payload = cloneBytes(f.Payload)
	if f.Asym != nil {
		a := *f.Asym
		a.SenderCertificate = cloneBytes(f.Asym.SenderCertificate)
		a.ReceiverCertificateThumbprint = cloneBytes(f.Asym.ReceiverCertificateThumbprint)
		out.Asym = &a
	}
	if f.Hello != nil {
		h := *f.Hello
		out.Hello = &h
	}
	if f.Ack != nil {
		a := *f.Ack
		out.Ack = &a
	}
	if f.Error != nil {
		e := *f.Error
		out.Error = &e
	}
	if f.Abort != nil {
		a := *f.Abort
		out.Abort = &a
	}
	return out
}

// cloneBytes copies b while preserving the nil-vs-empty distinction that the
// OPC UA length prefix encodes (-1 null vs 0-length).
func cloneBytes(b []byte) []byte {
	if b == nil {
		return nil
	}
	return append(make([]byte, 0, len(b)), b...)
}

// ComboAllowed reports whether the normative MessageType/IsFinal matrix
// permits the pair.
//
//	HEL, ACK, ERR, OPN, CLO -> only 'F'
//	MSG                     -> 'C', 'F', 'A'
func ComboAllowed(t MessageType, c ChunkType) bool {
	switch t {
	case TypeHello, TypeAcknowledge, TypeError, TypeOpenSecureChannel, TypeCloseSecureChannel:
		return c == ChunkFinal
	case TypeMessage:
		return c == ChunkIntermediate || c == ChunkFinal || c == ChunkAbort
	default:
		return false
	}
}

// NextSequence returns seq+1 in the UInt32 sequence space, wrapping from
// 0xFFFFFFFF to 0 as required by the 4-byte sequence counter.
func NextSequence(seq uint32) uint32 { return seq + 1 }

// SizeError describes a rejected MessageSize.
type SizeError struct {
	Size uint32
	Min  uint32
	Max  uint32
	Kind string // "small" or "large"
}

func (e *SizeError) Error() string {
	if e.Kind == "small" {
		return fmt.Sprintf("opcua/frame: MessageSize=%d is below minimum %d", e.Size, e.Min)
	}
	return fmt.Sprintf("opcua/frame: MessageSize=%d exceeds limit %d", e.Size, e.Max)
}

func (e *SizeError) Unwrap() error {
	if e.Kind == "small" {
		return ErrMessageSizeTooSmall
	}
	return ErrMessageSizeTooLarge
}

// LengthError describes a length-prefixed field boundary violation.
type LengthError struct {
	Field    string
	Length   int32
	Offset   int
	FrameLen int
	Max      int
	Reason   string
}

func (e *LengthError) Error() string {
	return fmt.Sprintf("opcua/frame: %s length prefix invalid at offset %d: length=%d frame=%d max=%d (%s)",
		e.Field, e.Offset, e.Length, e.FrameLen, e.Max, e.Reason)
}

func (e *LengthError) Unwrap() error { return ErrLengthPrefix }

// SequenceError reports an out-of-order SequenceNumber.
type SequenceError struct {
	ChannelID uint32
	Expected  uint32
	Got       uint32
	RequestID uint32
}

func (e *SequenceError) Error() string {
	return fmt.Sprintf("opcua/frame: channel=%d RequestId=%d sequence disorder: expected %d, got %d",
		e.ChannelID, e.RequestID, e.Expected, e.Got)
}

func (e *SequenceError) Unwrap() error { return ErrSequenceDisorder }

// AbortError carries the parsed abort body and the offending chunk sequence.
type AbortError struct {
	ChannelID      uint32
	SequenceNumber uint32
	RequestID      uint32
	Code           uint32
	Reason         string
}

func (e *AbortError) Error() string {
	return fmt.Sprintf("opcua/frame: peer aborted Message on channel=%d seq=%d RequestId=%d code=0x%08X reason=%q",
		e.ChannelID, e.SequenceNumber, e.RequestID, e.Code, e.Reason)
}

func (e *AbortError) Unwrap() error { return ErrAborted }
