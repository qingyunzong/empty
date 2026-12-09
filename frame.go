package openvpnframe

import "encoding/binary"

// Control-header offsets and sizes on the wire.
const (
	offsetFirstByte    = 0
	offsetLocalSession = 1
	offsetSequence     = offsetLocalSession + SessionIDSize // 9
	offsetAckCount     = offsetSequence + sequenceSize      // 13
	offsetAckArray     = offsetAckCount + ackCountSize      // 14
	remoteSessionSize  = SessionIDSize
	sequenceSize       = 4
	ackCountSize       = 1
	ackEntrySize       = 4

	// MinControlHeaderLen is the header length when N=0:
	// 1 (first) + 8 (local sid) + 4 (sequence) + 1 (count) + 8 (remote sid).
	MinControlHeaderLen = offsetAckArray + remoteSessionSize // 22

	// MaxAckCount is the largest ACK count representable by the one-byte
	// count field (the field encodes 0..255).
	MaxAckCount = 0xff

	// MaxControlHeaderLen is the header length for N=255.
	MaxControlHeaderLen = offsetAckArray + MaxAckCount*ackEntrySize + remoteSessionSize // 1042
)

// FrameKind identifies which header layout Decode selected.
type FrameKind uint8

const (
	// KindControl is a control/ACK frame with the full ACK header.
	KindControl FrameKind = iota
	// KindDataV1 is a P_DATA_V1 frame (opcode 6).
	KindDataV1
	// KindDataV2 is a P_DATA_V2 frame (opcode 9) with a 4-byte peer session.
	KindDataV2
	// KindUnknown is an opcode outside the table, only returned with
	// WithPermissiveOpcode.
	KindUnknown
)

// Header is the decoded control/ACK header. On success AckRaw aliases the
// input buffer and has length 4*AckCount; use AckID to read entries in
// big-endian order without allocating a decoded slice.
type Header struct {
	Opcode        Opcode
	KeyID         uint8
	LocalSession  SessionID
	Sequence      uint32
	AckCount      int
	AckRaw        []byte
	RemoteSession SessionID
	// HeaderEnd is the offset immediately after the remote session ID, i.e.
	// the end of the closed ACK header array boundary.
	HeaderEnd int
}

// AckID returns the big-endian Packet-ID of ACK entry i. The caller must use
// i < AckCount; ParseHeader guarantees AckRaw is exactly 4*AckCount bytes.
func (h Header) AckID(i int) uint32 {
	return binary.BigEndian.Uint32(h.AckRaw[i*ackEntrySize:])
}

// AckIDs decodes all ACK Packet-IDs into dst, reusing its backing array when
// it has sufficient capacity.
func (h Header) AckIDs(dst []uint32) []uint32 {
	if cap(dst) < h.AckCount {
		dst = make([]uint32, h.AckCount)
	}
	dst = dst[:h.AckCount]
	for i := 0; i < h.AckCount; i++ {
		dst[i] = h.AckID(i)
	}
	return dst
}

// Frame is the fully decoded frame view. Payload and AuthTail alias the
// input buffer; the Frame itself is the only heap allocation of Decode.
type Frame struct {
	Kind   FrameKind
	Opcode Opcode
	KeyID  uint8
	// Header is embedded so its fields (LocalSession, Sequence, AckCount,
	// RemoteSession, AckID, ...) are promoted directly on Frame.
	Header
	Peer PeerSessionID

	// HeaderEnd is the offset of the first payload byte.
	HeaderEnd int
	// Payload is the control-message or data payload after the header and
	// before any reserved authentication tail.
	Payload []byte
	// AuthTail is the reserved trailing HMAC segment (nil when no auth tail
	// policy was configured).
	AuthTail []byte
	// AuthLen is the configured expected auth-tail length.
	AuthLen int

	raw []byte
}

// SignedPrefix returns the bytes covered by the trailing authenticator under
// this package's framing convention: every byte preceding the auth tail.
// When no auth tail is configured it returns the whole frame.
func (f *Frame) SignedPrefix() []byte {
	if f.AuthLen > 0 && len(f.AuthTail) == f.AuthLen {
		return f.raw[:len(f.raw)-f.AuthLen]
	}
	return f.raw
}

// Option configures Decode. Options are value transformers so applying them
// never forces the configuration onto the heap on the hot path.
type Option func(decodeConfig) decodeConfig

type decodeConfig struct {
	authLen    int
	permissive bool
}

func applyOptions(opts []Option) decodeConfig {
	cfg := decodeConfig{}
	for _, opt := range opts {
		cfg = opt(cfg)
	}
	return cfg
}

// WithAuthTail reserves the last length bytes of the frame as a fixed-size
// HMAC authentication tail. If fewer than length bytes follow the header,
// Decode returns ErrTruncatedAuthTail. Common lengths are AuthLenMD5 (16),
// AuthLenSHA1 (20) and AuthLenSHA256 (32).
func WithAuthTail(length int) Option {
	return func(c decodeConfig) decodeConfig {
		c.authLen = length
		return c
	}
}

// WithPermissiveOpcode makes Decode accept opcodes outside the known table as
// KindUnknown instead of returning ErrUnknownOpcode. Only the first byte is
// validated in that mode; the caller owns further routing.
func WithPermissiveOpcode() Option {
	return func(c decodeConfig) decodeConfig {
		c.permissive = true
		return c
	}
}

// ParseHeader strictly parses a control/ACK-class header from buf. It is the
// zero-allocation hot path: on success the returned Header contains
// sub-slices of buf and no heap allocation is required. Every variable-length
// read is bounds-checked against the buffer before indexing.
func ParseHeader(buf []byte) (Header, error) {
	var h Header
	if len(buf) < 1 {
		return h, boundaryError(ErrShortFirstByte, "first-byte", 0, 1, 0)
	}
	op, keyID := ParseFirstByte(buf[offsetFirstByte])
	h.Opcode = op
	h.KeyID = keyID
	if !op.Control() {
		return h, boundaryError(ErrOpcodeClass, "opcode", offsetFirstByte, 1, len(buf))
	}

	// Staged fixed-field checks produce precise truncation errors.
	if len(buf) < offsetSequence {
		return h, boundaryError(ErrShortLocalSession, "local-session-id",
			offsetLocalSession, SessionIDSize, len(buf)-offsetLocalSession)
	}
	if len(buf) < offsetAckCount {
		return h, boundaryError(ErrShortSequence, "packet-id",
			offsetSequence, sequenceSize, len(buf)-offsetSequence)
	}
	if len(buf) < offsetAckArray {
		return h, boundaryError(ErrShortAckCount, "ack-count",
			offsetAckCount, ackCountSize, len(buf)-offsetAckCount)
	}

	h.LocalSession = SessionID(buf[offsetLocalSession:offsetSequence])
	h.Sequence = binary.BigEndian.Uint32(buf[offsetSequence:offsetAckCount])
	n := int(buf[offsetAckCount])
	h.AckCount = n

	arrayEnd := offsetAckArray + n*ackEntrySize
	remoteEnd := arrayEnd + remoteSessionSize
	if len(buf) < arrayEnd {
		// The declared ACK count runs past the buffer: the headline overrun.
		return h, boundaryError(ErrShortAckArray, "ack-array",
			offsetAckArray, n*ackEntrySize, len(buf)-offsetAckArray)
	}
	if len(buf) < remoteEnd {
		// The array itself is present but the closing remote session ID is
		// missing (especially dangerous when n > 0).
		return h, boundaryError(ErrShortRemoteSession, "remote-session-id",
			arrayEnd, remoteSessionSize, len(buf)-arrayEnd)
	}

	h.AckRaw = buf[offsetAckArray:arrayEnd]
	h.RemoteSession = SessionID(buf[arrayEnd:remoteEnd])
	h.HeaderEnd = remoteEnd
	return h, nil
}

// Decode parses any supported OpenVPN frame and applies the optional auth-tail
// boundary policy. It is safe for concurrent use because it only reads buf.
func Decode(buf []byte, opts ...Option) (*Frame, error) {
	frame := &Frame{}
	if err := decodeIntoConfig(buf, frame, applyOptions(opts)); err != nil {
		return nil, err
	}
	return frame, nil
}

// DecodeInto parses buf into the caller-owned frame, reusing its storage and
// avoiding per-packet Frame allocation when the caller pools Frame values.
// The frame is reset before decoding; slices inside it alias buf and remain
// valid only as long as buf is retained. On error the frame contents are
// undefined and the returned error describes the rejected boundary.
func DecodeInto(buf []byte, frame *Frame, opts ...Option) error {
	return decodeIntoConfig(buf, frame, applyOptions(opts))
}

func decodeIntoConfig(buf []byte, frame *Frame, cfg decodeConfig) error {
	if cfg.authLen < 0 {
		return boundaryError(ErrInvalidAuthLength, "auth-tail", 0, cfg.authLen, 0)
	}
	if len(buf) == 0 {
		return &ParseError{Field: "frame", Code: ErrEmptyFrame}
	}

	*frame = Frame{}

	op, keyID := ParseFirstByte(buf[0])
	frame.Opcode = op
	frame.KeyID = keyID
	frame.raw = buf

	switch {
	case op.Control():
		header, err := ParseHeader(buf)
		if err != nil {
			return err
		}
		frame.Kind = KindControl
		frame.Header = header
		frame.HeaderEnd = header.HeaderEnd

	case op == OpcodeDataV2:
		if len(buf) < offsetLocalSession+PeerSessionIDSize { // 5 bytes
			return boundaryError(ErrShortPeerSession, "peer-session-id",
				offsetLocalSession, PeerSessionIDSize, len(buf)-offsetLocalSession)
		}
		frame.Kind = KindDataV2
		frame.Peer = PeerSessionID(buf[offsetLocalSession : offsetLocalSession+PeerSessionIDSize])
		frame.HeaderEnd = offsetLocalSession + PeerSessionIDSize

	case op == OpcodeDataV1:
		frame.Kind = KindDataV1
		frame.HeaderEnd = 1 // P_DATA_V1 has only the opcode/key-id byte

	default:
		if !cfg.permissive {
			return boundaryError(ErrUnknownOpcode, "opcode", offsetFirstByte, 1, len(buf))
		}
		frame.Kind = KindUnknown
		frame.HeaderEnd = 1
	}

	body := buf[frame.HeaderEnd:]
	if cfg.authLen > 0 {
		if len(body) < cfg.authLen {
			return boundaryError(ErrTruncatedAuthTail, "hmac-auth-tail",
				frame.HeaderEnd, cfg.authLen, len(body))
		}
		frame.AuthLen = cfg.authLen
		frame.AuthTail = body[len(body)-cfg.authLen:]
		frame.Payload = body[:len(body)-cfg.authLen]
	} else {
		frame.Payload = body
	}
	return nil
}

// Parse is an alias for Decode, provided for callers that prefer the verb.
func Parse(buf []byte, opts ...Option) (*Frame, error) {
	return Decode(buf, opts...)
}
